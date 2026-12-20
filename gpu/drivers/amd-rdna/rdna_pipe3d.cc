// pipe_draw backend: general vertex and pixel shaders, render state and linear targets
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/amd-rdna/rdna_depth.h"
#include "drivers/amd-rdna/rdna_fp64.h"
#include "drivers/amd-rdna/rdna_format.h"
#include "drivers/amd-rdna/rdna_vertex.h"
#include "drivers/common/pm4.h"
#include "drivers/common/host_bindings.h"
#include "core/mem.h"
#include "core/util/sw_pipe.h"
#include "core/util/sw_fmt.h"
#include "core/shader/fmath.h"
#include "core/shader/linear_image.h"

namespace fb::rdna {
namespace {
namespace P = gpu::pipe;
namespace S = gpu::shader;
using F = abi::PipeFmt;

constexpr uint32_t kMaxVariants = 32;

struct PsVariant {
    PixelKey key;
    S::LinearImages imgs;
    PixelShader ps;
    uint64_t mc = 0;
    uint32_t gen = 0;
};

struct VsVariant {
    gpu::Vec<uint32_t> key;
    S::LinearImages imgs;
    VertexShader vs;
    uint64_t mc = 0;
    uint32_t gen = 0;
};

struct Program : ShaderBase {
    const S::Module* ir = nullptr;
    gpu::Vec<PsVariant*> ps;
    gpu::Vec<VsVariant*> vs;
    gpu::Vec<uint32_t> scratch_key; // reuse on hits, transfer to the variant on a miss
    Program() { graphics = true; }
    ~Program() {
        for (auto* v : ps) gpu::destroy(v);
        for (auto* v : vs) gpu::destroy(v);
    }
};

Program* prog(P::Shader* sh) { return reinterpret_cast<Program*>(sh); }

template <typename T>
void evict(gpu::Vec<T*>& list) {
    if (list.size() < kMaxVariants) return;
    gpu::destroy(list[0]);
    for (size_t i = 1; i < list.size(); ++i) list[i - 1] = list[i];
    list.pop();
}

const PsVariant* pixel_variant(Device& d, Program& p, const PixelKey& key, const S::LinearImages& imgs, const char*& why) {
    for (auto* v : p.ps)
        if (v->key == key && v->imgs == imgs) return v->ps.fs.code.empty() ? (why = v->ps.fs.why, nullptr) : v;
    evict(p.ps);
    auto* v = gpu::make<PsVariant>();
    if (!v || !p.ps.push(v)) {
        gpu::destroy(v);
        why = "out of memory";
        return nullptr;
    }
    v->key = key;
    v->imgs = imgs;
    S::Module lowered;
    const S::Module* ir = p.ir;
    if (!p.ir->images.empty()) {
        if (!imgs.lower(*p.ir, lowered)) {
            why = "pixel image lowering";
            v->ps.fs.code.clear();
            v->ps.fs.why = why;
            return nullptr;
        }
        ir = &lowered;
    }
    S::Module fp64;
    if (!lower_fp64(d.isa, ir, fp64)) {
        why = v->ps.fs.why = "pixel FP64 lowering";
        return nullptr;
    }
    if (!compile_pixel(d.isa, *ir, key, v->ps) || v->ps.fs.code.empty()) {
        why = v->ps.fs.why ? v->ps.fs.why : "pixel shader";
        v->ps.fs.code.clear();
        v->ps.fs.why = why;
        return nullptr;
    }
    return v;
}

// The VS depends on the linked FS inputs, which inputs are bound and their
// instance divisors, and the raster flags compile_vertex reads; formats and
// strides are in the descriptors.
bool vertex_key(const P::State& st, const PixelShader& ps, gpu::Vec<uint32_t>& key) {
    const auto& fs = *st.fs_ir;
    bool ok = key.push(static_cast<uint32_t>(ps.params.size())) && key.push(st.rs.flags & (abi::kPipeRsTwoSide | abi::kPipeRsProgPointSize)) &&
              key.push(st.rs.clip_mask);
    if (st.so.nbuf) {
        ok &= key.push(st.so.buf[0].stride) && key.push(st.so.ndecl);
        for (uint32_t i = 0; i < st.so.ndecl; ++i) {
            const auto& c = st.so.decl[i];
            ok &= key.push(static_cast<uint32_t>(c.sem)) && key.push(c.index) &&
                  key.push(c.offset | (uint32_t{c.first} << 16) | (uint32_t{c.count} << 24));
        }
    }
    for (uint8_t p : ps.params) ok &= key.push(uint32_t{static_cast<uint8_t>(fs.inputs[p].sem)} << 8 | fs.inputs[p].index);
    for (const auto& in : st.vs_ir->inputs) {
        uint32_t w = static_cast<uint32_t>(in.sem) << 28, div = 0;
        for (uint32_t a = 0; a < st.nattrib && in.sem == S::Sem::kGeneric; ++a) {
            const auto& at = st.attrib[a];
            if (at.location != in.index || at.slot >= P::kMaxVertexBuffers) continue;
            w |= 1u, div = st.vb[at.slot].divisor;
        }
        ok &= key.push(w) && key.push(div);
    }
    return ok;
}

const VsVariant* vertex_variant(Device& d, Program& p, const P::State& st, const PixelShader& ps,
                                const S::LinearImages& imgs, const char*& why) {
    auto& key = p.scratch_key;
    key.clear();
    if (!vertex_key(st, ps, key)) {
        why = "out of memory";
        return nullptr;
    }
    auto same = [&](const gpu::Vec<uint32_t>& k) {
        if (k.size() != key.size()) return false;
        for (size_t i = 0; i < k.size(); ++i)
            if (k[i] != key[i]) return false;
        return true;
    };
    for (auto* v : p.vs)
        if (same(v->key) && v->imgs == imgs) return v->vs.code.empty() ? (why = v->vs.why, nullptr) : v;
    evict(p.vs);
    auto* v = gpu::make<VsVariant>();
    if (!v || !p.vs.push(v)) {
        gpu::destroy(v);
        why = "out of memory";
        return nullptr;
    }
    v->key = static_cast<gpu::Vec<uint32_t>&&>(key);
    v->imgs = imgs;
    S::Module lowered;
    P::State st_low;
    const P::State* stp = &st;
    if (!st.vs_ir->images.empty()) {
        if (!imgs.lower(*st.vs_ir, lowered)) {
            why = "vertex image lowering";
            v->vs.code.clear();
            v->vs.why = why;
            return nullptr;
        }
        st_low = st;
        st_low.vs_ir = &lowered;
        stp = &st_low;
    }
    S::Module fp64;
    const auto* ir = stp->vs_ir;
    if (!lower_fp64(d.isa, ir, fp64)) {
        why = v->vs.why = "vertex FP64 lowering";
        return nullptr;
    }
    if (ir != stp->vs_ir) {
        if (stp == &st) st_low = st;
        st_low.vs_ir = ir;
        stp = &st_low;
    }
    if (!compile_vertex(d.isa, *stp, ps.params.data(), static_cast<uint32_t>(ps.params.size()), v->vs) || v->vs.code.empty()) {
        why = v->vs.why ? v->vs.why : "vertex shader";
        v->vs.code.clear();
        v->vs.why = why;
        return nullptr;
    }
    return v;
}

// Code lives in its own heap until the heap is reset as a whole. Wait for
// queued work before resetting the heap.
bool upload(Device& d, const gpu::Vec<uint32_t>& code, uint64_t& mc, uint32_t& gen) {
    if (gen == d.code_gen && mc) return true;
    // GFX10 and GFX11 prefetch past S_ENDPGM: keep 256 bytes of slack.
    const uint32_t bytes = (static_cast<uint32_t>(code.size()) * 4u + 256u + 255u) & ~255u;
    if (bytes > d.code_bytes) return false;
    if (d.code_used + bytes > d.code_bytes) {
        if (!gfx_ring_wait_idle(d, d.gfx)) return false;
        d.code_used = 0, ++d.code_gen;
    }
    auto* dst = reinterpret_cast<uint8_t*>(d.vram + d.code + d.code_used);
    for (size_t i = 0; i < code.size(); ++i) abi::wr_le32(dst + 4 * i, code[i]);
    __builtin_memset(dst + 4 * code.size(), 0, bytes - 4 * code.size());
    mc = d.mc + d.code + d.code_used;
    gen = d.code_gen;
    d.code_used += bytes;
    return true;
}

// Per-draw descriptors and staged data, bump-allocated in d.render after the
// resident depth tiles; waits idle on wrap so async draws never alias.
struct Frame {
    Device& d;
    uint64_t border_mc = 0;
    uint8_t* borders = nullptr;
    uint32_t floor = 0;
    uint32_t& used;
    Frame(Device& dev, uint32_t base = 0) : d(dev), floor(base), used(dev.frame_used) {
        if (used < floor) used = floor;
    }
    uint8_t* alloc(uint64_t size, uint64_t& mc, uint32_t align = 256) {
        if (!size) return nullptr;
        uint32_t pos = (used + align - 1) & ~(align - 1);
        if (pos >= d.render_bytes || size > d.render_bytes - pos) {
            if (!gfx_ring_wait_idle(d, d.gfx)) return nullptr;
            used = floor;
            pos = (used + align - 1) & ~(align - 1);
            if (pos >= d.render_bytes || size > d.render_bytes - pos) return nullptr;
        }
        mc = d.mc + d.render + pos;
        used = pos + static_cast<uint32_t>(size);
        return reinterpret_cast<uint8_t*>(d.vram + d.render + pos);
    }
};

// GPU address of a hardware-mode VRAM offset
uint64_t vram_mc(const Device& d, uint64_t off) {
    return d.buffer_address(off);
}

bool in_vram(const Device& d, const P::Mem& m) {
    return m.size && d.gpu_range(m.vram, m.size);
}

P::Surface host_surface(const Device& d, P::Surface s) {
    s.mem.vram = host_address(d, s.mem.vram);
    return s;
}

bool target_format(F fmt, const FormatInfo*& f) {
    f = format_info(fmt);
    return f && f->cb;
}

struct PassthroughVs {
    Isa isa = Isa::kGfx103;
    bool built = false;
    VertexShader vs;
    uint64_t mc = 0;
    uint32_t gen = 0;
};
constexpr uint32_t kMaxPassthroughParams = 32;
PassthroughVs g_pt_vs[kMaxPassthroughParams + 1]{};

PassthroughVs* passthrough_vs(Device& d, uint32_t nparams, const char*& why) {
    if (nparams > kMaxPassthroughParams) {
        why = "too many inputs";
        return nullptr;
    }
    auto& e = g_pt_vs[nparams];
    if (e.isa != d.isa) { e = {}; e.isa = d.isa; }
    if (e.built) return e.vs.code.empty() ? (why = e.vs.why ? e.vs.why : "passthrough vs", nullptr) : &e;
    S::Module vs_ir, fs_ir;
    vs_ir.stage = S::Stage::kVertex;
    fs_ir.stage = S::Stage::kFragment;
    const auto p_in = vs_ir.input(S::Sem::kGeneric, 0);
    const auto p_out = vs_ir.output(S::Sem::kPosition, 0);
    vs_ir.emit(S::Op::kMov, S::odst(p_out), S::isrc(p_in));
    uint8_t params[kMaxPassthroughParams]{};
    P::State st{};
    st.vs_ir = &vs_ir;
    st.fs_ir = &fs_ir;
    st.nattrib = nparams + 1u;
    st.attrib[0] = {0, 0, F::kR32G32B32A32Float, 0};
    for (uint32_t p = 0; p < nparams; ++p) {
        const auto in = vs_ir.input(S::Sem::kGeneric, static_cast<uint8_t>(p + 1u));
        const auto out = vs_ir.output(S::Sem::kGeneric, static_cast<uint8_t>(p));
        vs_ir.emit(S::Op::kMov, S::odst(out), S::isrc(in));
        fs_ir.input(S::Sem::kGeneric, static_cast<uint8_t>(p));
        params[p] = static_cast<uint8_t>(p);
        st.attrib[p + 1u] = {static_cast<uint8_t>(p + 1u), 0, F::kR32G32B32A32Float, static_cast<uint16_t>((p + 1u) * 16u)};
    }
    st.vb[0].stride = (nparams + 1u) * 16u;
    e.built = true;
    if (vs_ir.failed() || fs_ir.failed() || !compile_vertex(d.isa, st, params, nparams, e.vs) || e.vs.code.empty()) {
        why = e.vs.why ? e.vs.why : "passthrough vs";
        e.vs.code.clear();
        return nullptr;
    }
    return &e;
}

bool ms_surf_ok(const Device& d, const P::Surface& s, uint32_t samples, MsLayout& ml, bool layered = false) {
    const bool layers_ok = layered ? (s.layers >= 1 && s.layer + s.layers <= s.depth) : (s.layers == 1 && s.layer < s.depth);
    return s.samples == samples && !s.pitch && s.tex_width == s.width && s.tex_height == s.height && s.level == 0 &&
           layers_ok && in_vram(d, s.mem) &&
           ms_layout(s.fmt, samples, s.tex_width, s.tex_height, s.depth, ml) && ml.bytes <= s.mem.size;
}

// Everything pipe_draw_supported decides; pipe_draw fills the DrawState from it.
// Small cache of compiled GFX10.3 native HW tessellation pairs (merged LS-HS + TES).
struct TessEntry {
    const S::Module *vs_ir = nullptr, *tcs_ir = nullptr, *tes_ir = nullptr;
    gpu::Vec<uint32_t> vs_key;
    uint32_t patch_vertices = 0;
    TessLayout tl{};
    TessShader lshs{};
    VertexShader tes{};
    uint64_t hs_mc = 0, tes_mc = 0;
    uint32_t hs_gen = 0, tes_gen = 0;
};
struct TessCache {
    Isa isa = Isa::kGfx103;
    TessEntry entries[8]{};
    uint32_t next = 0;
};
TessCache g_tess_cache{};

TessEntry* tess_variant(Device& d, const P::State& st, const PixelShader& ps, const char*& why) {
    if (d.isa != Isa::kGfx103 || !st.vs_ir || !st.tcs_ir || !st.tes_ir) return nullptr;
    if (g_tess_cache.isa != d.isa) {
        g_tess_cache.isa = d.isa;
        g_tess_cache.next = 0;
        for (auto& e : g_tess_cache.entries) e = {};
    }
    gpu::Vec<uint32_t> vk;
    if (!vertex_key(st, ps, vk)) return nullptr;
    auto key_eq = [](const gpu::Vec<uint32_t>& a, const gpu::Vec<uint32_t>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i] != b[i]) return false;
        return true;
    };
    for (auto& e : g_tess_cache.entries) {
        if (e.vs_ir == st.vs_ir && e.tcs_ir == st.tcs_ir && e.tes_ir == st.tes_ir &&
            e.patch_vertices == st.patch_vertices && key_eq(e.vs_key, vk) &&
            !e.lshs.code.empty() && !e.tes.code.empty())
            return &e;
    }
    TessLayout tl{};
    if (!plan_tess(*st.vs_ir, *st.tcs_ir, *st.tes_ir, st.patch_vertices, tl)) {
        why = "tessellation layout";
        return nullptr;
    }
    TessShader lshs{};
    VertexShader tes{};
    if (!compile_lshs(d.isa, st, *st.vs_ir, *st.tcs_ir, *st.tes_ir, tl, lshs)) {
        why = lshs.why ? lshs.why : "lshs compile";
        return nullptr;
    }
    if (!compile_tes(d.isa, st, *st.tes_ir, tl, ps.params.data(), static_cast<uint32_t>(ps.params.size()), tes)) {
        why = tes.why ? tes.why : "tes compile";
        return nullptr;
    }
    if (!d.tess_off) {
        constexpr uint32_t kOcBytes = 512u << 10, kTfBytes = 128u << 10;
        const uint32_t off = d.alloc(kOcBytes + kTfBytes, 4096u);
        if (!off) {
            why = "tessellation ring memory";
            return nullptr;
        }
        d.tess_off = off, d.tess_bytes = kOcBytes, d.tf_bytes = kTfBytes, d.tess_rings_dirty = true;
    }
    auto& dst = g_tess_cache.entries[g_tess_cache.next++ & 7u];
    dst = {};
    dst.vs_ir = st.vs_ir, dst.tcs_ir = st.tcs_ir, dst.tes_ir = st.tes_ir;
    dst.vs_key = static_cast<gpu::Vec<uint32_t>&&>(vk);
    dst.patch_vertices = st.patch_vertices, dst.tl = tl;
    dst.lshs = static_cast<TessShader&&>(lshs);
    dst.tes = static_cast<VertexShader&&>(tes);
    return &dst;
}

// Small cache of compiled GFX10.3 native HW geometry shader pipelines (merged ES-GS + Copy VS, optionally with LS-HS).
struct GsEntry {
    const S::Module *vs_ir = nullptr, *tcs_ir = nullptr, *tes_ir = nullptr, *gs_ir = nullptr;
    gpu::Vec<uint32_t> vs_key;
    uint32_t patch_vertices = 0;
    bool has_tess = false;
    TessLayout tl{};
    TessShader lshs{};
    GsLayout gl{};
    GsShader esgs{};
    VertexShader copy_vs{};
    uint64_t hs_mc = 0, esgs_mc = 0, copy_mc = 0;
    uint32_t hs_gen = 0, esgs_gen = 0, copy_gen = 0;
};
struct GsCache {
    Isa isa = Isa::kGfx103;
    GsEntry entries[8]{};
    uint32_t next = 0;
};
GsCache g_gs_cache{};

GsEntry* gs_variant(Device& d, const P::State& st, const PixelShader& ps, const char*& why) {
    if (d.isa != Isa::kGfx103 || !st.vs_ir || !st.gs_ir) return nullptr;
    const bool has_tess = st.tcs_ir != nullptr && st.tes_ir != nullptr;
    if (bool(st.tcs_ir) != bool(st.tes_ir)) return nullptr;
    if (g_gs_cache.isa != d.isa) {
        g_gs_cache.isa = d.isa;
        g_gs_cache.next = 0;
        for (auto& e : g_gs_cache.entries) e = {};
    }
    gpu::Vec<uint32_t> vk;
    if (!vertex_key(st, ps, vk)) return nullptr;
    auto key_eq = [](const gpu::Vec<uint32_t>& a, const gpu::Vec<uint32_t>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i] != b[i]) return false;
        return true;
    };
    for (auto& e : g_gs_cache.entries) {
        if (e.vs_ir == st.vs_ir && e.tcs_ir == st.tcs_ir && e.tes_ir == st.tes_ir && e.gs_ir == st.gs_ir &&
            e.patch_vertices == (has_tess ? st.patch_vertices : 0u) && key_eq(e.vs_key, vk) &&
            !e.esgs.code.empty() && !e.copy_vs.code.empty())
            return &e;
    }
    TessLayout tl{};
    TessShader lshs{};
    if (has_tess) {
        if (!plan_tess(*st.vs_ir, *st.tcs_ir, *st.tes_ir, st.patch_vertices, tl)) {
            why = "tessellation layout";
            return nullptr;
        }
        if (!compile_lshs(d.isa, st, *st.vs_ir, *st.tcs_ir, *st.tes_ir, tl, lshs)) {
            why = lshs.why ? lshs.why : "lshs compile";
            return nullptr;
        }
    }
    const S::Module& es_ir = has_tess ? *st.tes_ir : *st.vs_ir;
    GsLayout gl{};
    if (!plan_gs(st, es_ir, *st.gs_ir, ps.params.data(), static_cast<uint32_t>(ps.params.size()), gl)) {
        why = "gs layout";
        return nullptr;
    }
    GsShader esgs{};
    VertexShader copy_vs{};
    if (!compile_esgs(d.isa, st, es_ir, *st.gs_ir, gl, has_tess ? &tl : nullptr, esgs)) {
        why = esgs.why ? esgs.why : "esgs compile";
        return nullptr;
    }
    if (!compile_gs_copy(d.isa, gl, copy_vs)) {
        why = copy_vs.why ? copy_vs.why : "gs copy compile";
        return nullptr;
    }
    if (has_tess && !d.tess_off) {
        constexpr uint32_t kOcBytes = 512u << 10, kTfBytes = 128u << 10;
        const uint32_t off = d.alloc(kOcBytes + kTfBytes, 4096u);
        if (!off) {
            why = "tessellation ring memory";
            return nullptr;
        }
        d.tess_off = off, d.tess_bytes = kOcBytes, d.tf_bytes = kTfBytes, d.tess_rings_dirty = true;
    }
    if (!d.gsvs_off) {
        constexpr uint32_t kGsvsBytes = 4u << 20;
        const uint32_t off = d.alloc(kGsvsBytes, 256u);
        if (!off) {
            why = "gsvs ring memory";
            return nullptr;
        }
        d.gsvs_off = off, d.gsvs_bytes = kGsvsBytes, d.gs_rings_dirty = true;
    }
    auto& dst = g_gs_cache.entries[g_gs_cache.next++ & 7u];
    dst = {};
    dst.vs_ir = st.vs_ir, dst.tcs_ir = st.tcs_ir, dst.tes_ir = st.tes_ir, dst.gs_ir = st.gs_ir;
    dst.vs_key = static_cast<gpu::Vec<uint32_t>&&>(vk);
    dst.patch_vertices = has_tess ? st.patch_vertices : 0u;
    dst.has_tess = has_tess, dst.tl = tl, dst.lshs = static_cast<TessShader&&>(lshs);
    dst.gl = gl, dst.esgs = static_cast<GsShader&&>(esgs), dst.copy_vs = static_cast<VertexShader&&>(copy_vs);
    return &dst;
}

struct Plan {
    const PsVariant* ps = nullptr;
    const VsVariant* vs = nullptr;
    PassthroughVs* pt_vs = nullptr;
    TessEntry* tess = nullptr;
    GsEntry* gs = nullptr;
    uint32_t width = 0, height = 0, ntargets = 0;
    uint8_t samples = 1;
    bool compute_capture = false;
    bool depth = false, noop = false, sw_geom = false, hw_tess = false, hw_gs = false;
    uint8_t fp16_targets = 0;
};

// Use a typed buffer descriptor so the index can cover the full texel
// range. Apply the view swizzle after format selection.
bool texel_buffer(const Device& d, const P::Texture& t, uint32_t words[4]) {
    const uint32_t stride = P::fmt_info(t.fmt).bytes;
    const char* why = nullptr;
    if (d.isa != Isa::kGfx103 || t.target != abi::PipeTexTarget::kBuffer || !in_vram(d, t.mem) ||
        !stride || uint64_t{stride} * t.width != t.mem.size ||
        !vertex_descriptor(d.isa, t.fmt, stride, vram_mc(d, t.mem.vram), t.mem.size, words, why)) return false;
    const uint32_t sel = words[3] & 0xfffu;
    words[3] &= ~0xfffu;
    for (uint32_t i = 0; i < 4; ++i) {
        const auto c = t.swizzle[i];
        const uint32_t chan = c <= abi::kPipeSwzA ? (sel >> (3 * c)) & 7u : uint32_t{c == abi::kPipeSwz1};
        words[3] |= chan << (3 * i);
    }
    return true;
}

// Linear MSAA stores a contiguous plane per sample. Bind just the
// selected layer as packed depth/stencil or typed RGBA8.
bool linear_ms_plane(const Device& d, const P::Texture& t, uint32_t words[8]) {
    const uint32_t pitch = P::linear_pitch(t, 0);
    const bool rgba = t.fmt == F::kR8G8B8A8Unorm || t.fmt == F::kB8G8R8A8Unorm;
    if (d.isa != Isa::kGfx103 || t.driver_layout || t.driver_zs || t.tiling ||
        (!rgba && t.fmt != F::kZ24UnormS8Uint) || t.samples <= 1 || t.samples > 8 ||
        !t.width || !t.height || t.width > 16384 || t.height > 16384 ||
        t.levels != 1 || t.base_level || t.first_layer >= t.depth || P::view_layers(t) != 1 ||
        (pitch & 3u) || pitch < t.width * 4 || !in_vram(d, t.mem)) return false;
    const auto gb = t.stencil ? abi::kPipeSwz0 : abi::kPipeSwzR;
    if (rgba) {
        if (t.stencil) return false;
        for (unsigned i = 0; i < 4; ++i) if (t.swizzle[i] != i) return false;
    } else if (t.swizzle[0] != abi::kPipeSwzR || t.swizzle[1] != gb ||
        t.swizzle[2] != gb || t.swizzle[3] != abi::kPipeSwz1) return false;
    const uint64_t bytes = uint64_t{pitch} * t.height * t.samples;
    if (bytes > UINT32_MAX) return false;
    const uint64_t off = t.first_layer * bytes;
    const char* why;
    if (off > t.mem.size || bytes > t.mem.size - off ||
        !vertex_descriptor(d.isa, rgba ? t.fmt : F::kR32Uint, 4, vram_mc(d, t.mem.vram) + off, bytes, words, why)) return false;
    words[4] = t.width, words[5] = t.height, words[6] = pitch / 4;
    words[7] = (t.samples << 3) | (rgba ? 4u : 0u) | 1u | (t.stencil ? 2u : 0u); // native MSAA has word 7 clear
    return true;
}

// Non-indexed lists have a unique, ordered record number in v0.
// Keep indexed draws and incomplete primitives on the assembly path.
bool vertex_capture(const Device& d, const P::State& st, const P::Draw& draw) {
    const auto& so = st.so;
    const auto& b = so.buf[0];
    using M = abi::PipePrim;
    const unsigned width = draw.prim == M::kPoints ? 1 : draw.prim == M::kLines ? 2 : draw.prim == M::kTriangles ? 3 : 0;
    if (d.isa != Isa::kGfx103 || !width || draw.indexed || draw.instances != 1 || draw.count % width ||
        so.nbuf != 1 || !so.ndecl || b.stream || !b.stride || ((b.mem.vram | b.stride) & 3) ||
        !in_vram(d, b.mem) || !st.vs_ir->sbufs.empty() || !st.vs_ir->images.empty() ||
        uint64_t{draw.count} * b.stride > UINT32_MAX ||
        (uint64_t{so.append ? so.vertices[0] : 0} + draw.count) > b.mem.size / b.stride) return false;
    for (uint32_t i = 0; i < so.ndecl; ++i) {
        const auto& c = so.decl[i];
        if (c.buffer || c.stream || !c.count || c.first + c.count > 4 || c.offset + c.count * 4u > b.stride) return false;
    }
    return true;
}

const char* plan_draw(Device& d, const P::State& st, const P::Draw& draw, Plan& pl) {
    if (st.so.nbuf && stream_draw(d, st, draw, nullptr)) {
        pl.compute_capture = true;
        return nullptr;
    }
    if (!d.gfx.ready) return "graphics ring lost";
    if (!st.vs || !st.fs || !st.vs_ir || !st.fs_ir) return "fixed function";
    // Layer and viewport outputs select a render slice and viewport per
    // primitive. Use the span path so each submission binds the right pair.
    const auto& last = st.gs_ir ? *st.gs_ir : st.tes_ir ? *st.tes_ir : *st.vs_ir;
    bool spans = false, primitive_id = false;
    for (const auto& o : last.outputs) {
        spans |= d.isa == Isa::kGfx103 && (o.sem == S::Sem::kLayer || o.sem == S::Sem::kViewport);
        primitive_id |= o.sem == S::Sem::kPrimitiveId;
    }
    for (const auto& in : st.fs_ir->inputs) {
        if (in.sem != S::Sem::kPrimitiveId) continue;
        if (!st.gs_ir || !primitive_id) return "generated primitive ID";
        spans = true;
    }
    const bool want_tess = !spans && d.isa == Isa::kGfx103 && st.tes_ir && st.tcs_ir && !st.gs_ir &&
                           draw.prim == abi::PipePrim::kPatches && st.patch_vertices >= 1 && st.patch_vertices <= 32 &&
                           !st.count_prims && !st.count_stats && !st.so.nbuf && st.views == 1 &&
                           !(st.rs.flags & abi::kPipeRsDiscard) &&
                           st.vs_ir->sbufs.empty() && st.vs_ir->images.empty() && st.vs_ir->samplers.empty() &&
                           st.tcs_ir->sbufs.empty() && st.tcs_ir->images.empty() && st.tcs_ir->samplers.empty() &&
                           st.tes_ir->images.empty();
    const bool want_gs = !spans && d.isa == Isa::kGfx103 && st.gs_ir && (bool(st.tcs_ir) == bool(st.tes_ir)) &&
                         (!st.tes_ir || (draw.prim == abi::PipePrim::kPatches && st.patch_vertices >= 1 && st.patch_vertices <= 32)) &&
                         !st.count_prims && !st.count_stats && !st.so.nbuf && st.views == 1 &&
                         !(st.rs.flags & abi::kPipeRsDiscard) &&
                         st.vs_ir->sbufs.empty() && st.vs_ir->images.empty() && st.vs_ir->samplers.empty() &&
                         (!st.tcs_ir || (st.tcs_ir->sbufs.empty() && st.tcs_ir->images.empty() && st.tcs_ir->samplers.empty())) &&
                         (!st.tes_ir || (st.tes_ir->sbufs.empty() && st.tes_ir->images.empty() && st.tes_ir->samplers.empty())) &&
                         st.gs_ir->sbufs.empty() && st.gs_ir->images.empty() && st.gs_ir->samplers.empty();
    bool sw_geom = (spans || st.gs_ir || st.tcs_ir || st.tes_ir) && !want_tess && !want_gs;
    pl.sw_geom = sw_geom;
    pl.hw_tess = want_tess || (want_gs && st.tes_ir != nullptr);
    pl.hw_gs = want_gs;
    if (st.so.nbuf && !(sw_geom && st.tes_ir && st.gs_ir) && (sw_geom || !vertex_capture(d, st, draw))) return st.gs_ir ? "geometry stream output" : st.tes_ir ? "tessellation stream output" : "vertex stream output";
    if (!st.views || st.views > abi::kPipeMaxViewports) return "viewports";
    const uint32_t rs = st.rs.flags;
    if (rs & abi::kPipeRsDiscard) {
        if (!st.so.nbuf && !st.gfx_stores && !st.count_stats && !st.count_prims) {
            pl.noop = true;
            return nullptr;
        }
    }
    const bool is_pt = draw.prim == abi::PipePrim::kPoints;
    const bool is_line = draw.prim == abi::PipePrim::kLines || draw.prim == abi::PipePrim::kLineStrip ||
                         draw.prim == abi::PipePrim::kLineLoop;
    const bool is_adj = draw.prim == abi::PipePrim::kLinesAdj || draw.prim == abi::PipePrim::kLineStripAdj ||
                        draw.prim == abi::PipePrim::kTrianglesAdj || draw.prim == abi::PipePrim::kTriangleStripAdj;
    if (!sw_geom && !pl.hw_tess) {
        if (draw.prim > abi::PipePrim::kPolygon && (!want_gs || !is_adj)) return "primitive type";
        const uint32_t min_verts = is_pt ? 1u : is_line ? 2u
                                   : (draw.prim == abi::PipePrim::kTrianglesAdj || draw.prim == abi::PipePrim::kTriangleStripAdj) ? 6u
                                   : (draw.prim == abi::PipePrim::kQuads || draw.prim == abi::PipePrim::kQuadStrip ||
                                      draw.prim == abi::PipePrim::kLinesAdj || draw.prim == abi::PipePrim::kLineStripAdj) ? 4u : 3u;
        if (draw.count < min_verts) {
            pl.noop = true;
            return nullptr;
        }
    } else if (pl.hw_tess) {
        if (draw.count < st.patch_vertices) {
            pl.noop = true;
            return nullptr;
        }
    } else if (draw.prim == abi::PipePrim::kPatches && (!st.tes_ir || !st.patch_vertices)) {
        return "primitive type";
    }
    const bool poly_pt = st.rs.poly_front == abi::PipePolyMode::kPoint || st.rs.poly_back == abi::PipePolyMode::kPoint;
    const bool poly_line = st.rs.poly_front == abi::PipePolyMode::kLine || st.rs.poly_back == abi::PipePolyMode::kLine;
    if ((is_line || poly_line || sw_geom) && (rs & (abi::kPipeRsLineSmooth | abi::kPipeRsLineStipple))) return "line state";
    if ((is_pt || poly_pt || sw_geom) && (rs & abi::kPipeRsPointSmooth)) return "point state";
    if ((is_pt || poly_pt || sw_geom) && (rs & abi::kPipeRsProgPointSize) && d.isa != Isa::kGfx103) return "point state";
    if (rs & abi::kPipeRsPolyStipple) return "polygon stipple";
    const uint32_t samples = P::target_samples(st);
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8)
        return "multisampling";
    pl.samples = static_cast<uint8_t>(samples);
    if (samples == 1 && !(st.ms.mask & 1)) return "sample mask";
    const auto& sten = P::stencil_target(st);
    if (st.ds.stencil && (!st.zs.valid() || (samples == 1 && !P::fmt_has_stencil(sten.fmt)))) return "stencil";
    // Targets: linear 256-byte aligned (1x) or native 64 KiB tiled (2x/4x/8x) in VRAM.
    pl.width = pl.height = UINT32_MAX;
    for (uint32_t i = 0; i < st.ncolor && i < P::kMaxTargets; ++i) {
        const auto& c = st.color[i];
        if (!c.valid()) continue;
        const FormatInfo* f;
        if (!target_format(c.fmt, f)) return "target format";
        if (samples > 1) {
            MsLayout ml;
            if (!ms_surf_ok(d, c, samples, ml, sw_geom) || ml.depth) return "multisampled target layout";
        } else {
            if (c.tiling || c.driver_zs || !c.pitch || (!sw_geom && c.layers != 1) || !c.layers) return "target layout";
            if ((c.pitch & 255) || (c.layers > 1 && (!c.layer_stride || (c.layer_stride & 255)))) return "target pitch";
            if (!in_vram(d, c.mem)) return "target memory";
            if (vram_mc(d, c.mem.vram) & 255) return "target alignment";
            const uint64_t plane_bytes = uint64_t{c.pitch} * (c.height - 1) + uint64_t{c.width} * P::fmt_info(c.fmt).bytes;
            const uint64_t total_bytes = (c.layers > 1 ? uint64_t{c.layer_stride} * (c.layers - 1) : 0u) + plane_bytes;
            if (c.width > 16384 || c.height > 16384 || total_bytes > c.mem.size) return "target extent";
        }
        const auto& b = st.blend[i];
        // On Navi 23, a 32-bit ABGR export corrupts blending into adjacent pixels
        // on a linear RGBA8 target. Use a packed FP16 export for this case.
        if (d.isa == Isa::kGfx103 && b.enable && !b.logic && !P::fmt_is_integer(c.fmt)) {
            if (f->cb == 10 && f->number == 0) pl.fp16_targets |= b.dual_source() ? 3u : 1u << i;
            else if (c.fmt != F::kR32G32B32A32Float) return "GFX10.3 color blending";
        }
        uint32_t ctl;
        const char* why = nullptr;
        if (i && b.dual_source()) return "dual-source blending on target";
        if (!P::fmt_is_integer(c.fmt) && !b.logic && !blend_control(d.isa, b, ctl, why)) return why;
        if (b.logic && P::fmt_info(c.fmt).kind == P::kFloat) return "logic op on float target";
        if (c.width < pl.width) pl.width = c.width;
        if (c.height < pl.height) pl.height = c.height;
        pl.ntargets = i + 1;
    }
    pl.depth = st.zs.valid() && (st.ds.depth_test || st.ds.bounds || st.ds.stencil);
    if (pl.depth) {
        const auto& z = st.zs;
        if (samples > 1) {
            MsLayout ml;
            if (!ms_surf_ok(d, z, samples, ml, sw_geom) || (!ml.depth && !ml.stencil)) return "multisampled depth layout";
            if (st.ds.stencil && !st.stencil.valid() && !ml.stencil) return "stencil format";
            if (st.ds.stencil && st.stencil.valid() &&
                (sten.layer != z.layer || !ms_surf_ok(d, sten, samples, ml, sw_geom) || !ml.stencil))
                return "multisampled stencil layout";
        } else {
            if (z.fmt != F::kZ16Unorm && z.fmt != F::kZ24UnormS8Uint && z.fmt != F::kZ32Float && z.fmt != F::kZ32FloatS8X24Uint)
                return "depth format";
            if (z.tiling || z.driver_zs || !z.pitch || (!sw_geom && z.layers != 1) || !z.layers || !in_vram(d, z.mem))
                return "depth layout";
            if (st.ds.stencil && st.stencil.valid() && (sten.tiling || sten.driver_zs || !sten.pitch ||
                sten.layers != 1 || !in_vram(d, sten.mem))) return "stencil layout";
            if (z.layers > 1) {
                const uint64_t plane_bytes = uint64_t{z.pitch} * (z.height - 1) + uint64_t{z.width} * P::fmt_info(z.fmt).bytes;
                if (!z.layer_stride || uint64_t{z.layer_stride} * (z.layers - 1) + plane_bytes > z.mem.size)
                    return "depth layout";
            }
        }
        if (!pl.ntargets) pl.width = z.width, pl.height = z.height;
        if (z.width != pl.width || z.height != pl.height) return "depth size";
    }
    if (!pl.ntargets && !pl.depth) pl.width = pl.height = (rs & abi::kPipeRsDiscard) ? 1u : 16384u;
    if (pl.width > 16384 || pl.height > 16384 || !pl.width || !pl.height) return "target size";
    // Viewport within the signed rasterizer range.
    auto fits = [](float v) { return v >= -32768.0f && v < 32768.0f; };
    for (uint32_t vi = 0; vi < st.views; ++vi) {
        const auto& vp = P::view(st, vi).vp;
        if (!(vp.w > 0) || vp.h == 0 || !fits(vp.x) || !fits(vp.y) || !fits(vp.x + vp.w) || !fits(vp.y + vp.h) ||
            !(vp.znear >= 0 && vp.znear <= 1 && vp.zfar >= 0 && vp.zfar <= 1)) return "viewport";
    }
    // Select the base-level variant only when every bound pixel sampler permits it.
    bool single_level = d.isa == Isa::kGfx103 && !st.fs_ir->samplers.empty();
    // Textures of both vertex and pixel shaders (only FS for sw_geom, since VS/TCS/TES/GS sample in CPU).
    for (uint32_t stg = sw_geom ? 1u : 0u; stg < 2; ++stg) {
        const auto& smps = stg ? st.fs_ir->samplers : st.vs_ir->samplers;
        for (const auto& smp : smps) {
            if (smp.unit >= P::kMaxUnits) return "texture unit";
            const auto& b = st.tex[stg][smp.unit];
            if (!b.bound()) continue;
            uint64_t off, bytes;
            uint32_t samp[4];
            const char* why = nullptr;
            if (smp.target == S::TexTarget::k2DMS && b.tex.samples > 1 && !b.tex.driver_layout) {
                uint32_t words[8];
                if (linear_ms_plane(d, b.tex, words)) continue;
            }
            if (smp.target == S::TexTarget::kBuffer) {
                if (!texel_buffer(d, b.tex, samp)) return "texel buffer";
                continue;
            }
            if (!image_view(b.tex, off, bytes, why) || !sampler_descriptor(d.isa, b, samp, why, true)) return why;
            if (!in_vram(d, b.tex.mem)) return "texture memory";
            const uint32_t last = b.tex.max_level < b.tex.levels - 1 ? b.tex.max_level : b.tex.levels - 1;
            if (last > b.tex.base_level) {
                if (stg == 1 && b.samp.mip != abi::PipeMipFilter::kNone) single_level = false;
                if (last - b.tex.base_level > 15u) return "mipmapped texture";
                for (uint32_t lvl = b.tex.base_level + 1u; lvl <= last; ++lvl) {
                    P::Texture tk = b.tex;
                    tk.base_level = static_cast<uint8_t>(lvl);
                    if (!image_view(tk, off, bytes, why)) return why;
                }
            }
        }
    }
    if (!sw_geom) {
        // Vertex buffers in VRAM, formats, strides and alignment the typed V# takes.
        for (uint32_t a = 0; a < st.nattrib; ++a) {
            const auto& at = st.attrib[a];
            if (at.slot >= P::kMaxVertexBuffers) return "vertex buffer";
            const auto& vb = st.vb[at.slot];
            if (!in_vram(d, vb.mem)) return "vertex buffer memory";
            uint32_t w[4];
            const char* why = nullptr;
            if (!vertex_descriptor(d.isa, at.fmt, vb.stride, vram_mc(d, vb.mem.vram) + at.offset, vb.mem.size, w, why)) return why;
        }
        if (draw.indexed) {
            const uint32_t n = st.ib.index_bytes;
            const uint64_t first = uint64_t{draw.first} * n;
            if (!in_vram(d, st.ib.mem) || d.high_range(st.ib.mem.vram, st.ib.mem.size) || (n != 1 && n != 2 && n != 4) ||
                first > st.ib.mem.size || uint64_t{draw.count} * n > st.ib.mem.size - first)
                return "index buffer memory";
        }
    }
    S::LinearImages stage_imgs[2]{};
    for (uint32_t s = sw_geom ? 1u : 0u; s < 2; ++s) {
        const auto& ir = *(s ? st.fs_ir : st.vs_ir);
        for (const auto& u : ir.cbufs) {
            if (u.binding >= P::kMaxCbufs) return "constant buffer";
            const auto& c = st.cb[s][u.binding];
            if (!c.cpu && c.bytes && !in_vram(d, c.mem)) return "constant buffer memory";
        }
        for (const auto& sb : ir.sbufs) {
            if (sb.binding >= P::kMaxGfxStorageBufs) return "storage buffer";
            const auto& b = st.gfx_sbuf[s][sb.binding];
            if (b.size && !in_vram(d, b)) return "storage buffer memory";
        }
        if (!ir.images.empty()) {
            if (!stage_imgs[s].plan(ir, st.gfx_img[s])) return "storage image";
            for (const auto& im : ir.images) {
                const auto& m = st.gfx_img[s][im.unit].tex.mem;
                if (m.size && !in_vram(d, m)) return "storage image memory";
            }
        }
    }
    if (pl.hw_tess) {
        const uint32_t stgs[2] = {P::kStageTcs, P::kStageTes};
        for (uint32_t stg : stgs) {
            const auto& ir = *(stg == P::kStageTcs ? st.tcs_ir : st.tes_ir);
            for (const auto& u : ir.cbufs) {
                if (u.binding >= P::kMaxCbufs) return "constant buffer";
                const auto& c = st.cb[stg][u.binding];
                if (!c.cpu && c.bytes && !in_vram(d, c.mem)) return "constant buffer memory";
            }
            for (const auto& sb : ir.sbufs) {
                if (sb.binding >= P::kMaxGfxStorageBufs) return "storage buffer";
                const auto& b = st.gfx_sbuf[stg][sb.binding];
                if (b.size && !in_vram(d, b)) return "storage buffer memory";
            }
            for (const auto& smp : ir.samplers) {
                if (smp.unit >= P::kMaxUnits) return "texture unit";
                const auto& b = st.tex[stg][smp.unit];
                if (!b.bound()) continue;
                uint64_t off, bytes;
                uint32_t samp[4];
                const char* why_t = nullptr;
                if (!image_view(b.tex, off, bytes, why_t) || !sampler_descriptor(d.isa, b, samp, why_t)) return why_t;
                if (!in_vram(d, b.tex.mem)) return "texture memory";
            }
        }
    }
    if (want_gs) {
        for (const auto& u : st.gs_ir->cbufs) {
            if (u.binding >= P::kMaxCbufs) return "constant buffer";
            const auto& c = st.cb[P::kStageGs][u.binding];
            if (!c.cpu && c.bytes && !in_vram(d, c.mem)) return "constant buffer memory";
        }
    }
    PixelKey key;
    key.single_level = single_level;
    key.flat_colors = rs & abi::kPipeRsFlatShade;
    key.alpha_to_one = st.ms.alpha_to_one;
    key.fp16_targets = pl.fp16_targets;
    key.dual_source = d.isa == Isa::kGfx103 && pl.ntargets && st.blend[0].dual_source();
    key.flip_y = P::coord_rows(st.rs.flags, st.rs.coord_row, pl.height).scale < 0.0f;
    key.samples = pl.samples;
    key.targets = static_cast<uint8_t>(pl.ntargets ? pl.ntargets : 1);
    const char* why = nullptr;
    pl.ps = pixel_variant(d, *prog(st.fs), key, stage_imgs[1], why);
    if (!pl.ps) return why;
    if (want_gs) {
        pl.gs = gs_variant(d, st, pl.ps->ps, why);
        if (pl.gs) return nullptr;
        // Fall back to sw_geom if native HW GS declined this shader/layout.
        pl.hw_gs = false;
        pl.hw_tess = false;
        pl.sw_geom = true;
        sw_geom = true;
    } else if (want_tess) {
        pl.tess = tess_variant(d, st, pl.ps->ps, why);
        if (pl.tess) return nullptr;
        // Fall back to sw_geom if native HW tessellation declined this shader/layout.
        pl.hw_tess = false;
        pl.sw_geom = true;
        sw_geom = true;
    }
    if (sw_geom) {
        if (st.so.nbuf && !patch_stream(d, st, draw, pl.ps->ps.params.data(), pl.ps->ps.params.size(), nullptr))
            return "geometry stream output";
        pl.pt_vs = passthrough_vs(d, static_cast<uint32_t>(pl.ps->ps.params.size()), why);
        return pl.pt_vs ? nullptr : why;
    }
    pl.vs = vertex_variant(d, *prog(st.vs), st, pl.ps->ps, stage_imgs[0], why);
    return pl.vs ? nullptr : why;
}

// gpu-srv serializes draws. Draw::supported covers exactly the draw just
// checked, including the lifetime of its shader variants. A query change
// clears the mark, and separate 2D probes never set it on their draws.
struct PendingPlan {
    const P::State* state = nullptr;
    Plan plan;

    bool take(const P::State& st, const P::Draw& draw, Plan& out) {
        const bool hit = draw.supported && state == &st;
        state = nullptr;
        if (hit) out = plan;
        return hit;
    }
};
constinit PendingPlan g_pending{};

bool supported(FbDev* self, const P::State& st, const P::Draw& draw) {
    auto& d = *reinterpret_cast<Device*>(self);
    g_pending = {};
    const char* why = plan_draw(d, st, draw, g_pending.plan);
    if (why) self->pipe_reason = why;
    else g_pending.state = &st;
    return !why;
}

void raw_descriptor(Isa isa, uint8_t* dst, uint64_t mc, uint64_t bytes) {
    raw_buffer(isa, dst, mc, bytes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(bytes));
}

// Constant buffer table: one raw V# per binding of the stage.
bool constants(Frame& f, const P::State& st, uint32_t stage, const S::Module& ir, uint64_t& table) {
    auto* t = f.alloc(16 * P::kMaxCbufs, table);
    if (!t) return false;
    __builtin_memset(t, 0, 16 * P::kMaxCbufs);
    for (const auto& u : ir.cbufs) {
        const auto& c = st.cb[stage][u.binding];
        if (!c.bytes) continue;
        uint64_t mc;
        if (c.cpu) {
            auto* dst = f.alloc(c.bytes, mc, 16);
            if (!dst) return false;
            __builtin_memcpy(dst, c.cpu, c.bytes);
        } else {
            mc = vram_mc(f.d, c.mem.vram);
        }
        raw_descriptor(f.d.isa, t + 16 * u.binding, mc, c.cpu ? c.bytes : c.mem.size < c.bytes ? c.mem.size : c.bytes);
    }
    return true;
}

bool storage_bufs(Frame& f, const P::State& st, uint32_t stage, const S::Module& ir,
                  const S::LinearImages& imgs, uint64_t& table) {
    table = 0;
    if (ir.sbufs.empty() && ir.images.empty()) return true;
    constexpr uint32_t kSlots = 32;
    auto* t = f.alloc(16 * kSlots, table);
    if (!t) return false;
    __builtin_memset(t, 0, 16 * kSlots);
    for (const auto& sb : ir.sbufs) {
        const auto& b = st.gfx_sbuf[stage][sb.binding];
        if (!b.size) continue;
        raw_descriptor(f.d.isa, t + 16 * sb.binding, vram_mc(f.d, b.vram), b.size & ~3ull);
    }
    for (const auto& im : ir.images) {
        const auto& v = imgs.views[im.unit];
        const auto& m = st.gfx_img[stage][im.unit].tex.mem;
        if (!m.size || !v.slice || !v.d) continue;
        raw_descriptor(f.d.isa, t + 16 * imgs.slot[im.unit], vram_mc(f.d, m.vram) + v.offset, (v.slice * v.d) & ~3ull);
    }
    return true;
}

// Vertex input table. Descriptors start at the draw's first record, so the
// hardware vertex index counts from it (sequential first or base vertex), and
// instance rate ones at the base instance.
bool inputs(Frame& f, const P::State& st, const P::Draw& draw, int64_t base, uint64_t& table) {
    const auto& ir = *st.vs_ir;
    const uint32_t n = static_cast<uint32_t>(ir.inputs.size());
    auto* t = f.alloc(16 * n + 16, table);
    if (!t) return false;
    __builtin_memset(t, 0, 16 * n + 16);
    abi::wr_le32(t + 16 * n, static_cast<uint32_t>(base));
    for (uint32_t i = 0; i < n; ++i) {
        const auto& io = ir.inputs[i];
        if (io.sem != S::Sem::kGeneric) continue;
        const P::Attrib* attr = nullptr;
        for (uint32_t a = 0; a < st.nattrib; ++a)
            if (st.attrib[a].location == io.index) attr = &st.attrib[a];
        uint64_t mc;
        if (attr) {
            const auto& vb = st.vb[attr->slot];
            const int64_t start = (vb.divisor ? int64_t{draw.base_instance} : base) * vb.stride + attr->offset;
            if (start < 0) return false;
            const uint64_t at = static_cast<uint64_t>(start);
            const uint64_t span = at < vb.mem.size ? vb.mem.size - at : 0;
            uint32_t w[4];
            const char* why;
            if (!vertex_descriptor(f.d.isa, attr->fmt, vb.stride, vram_mc(f.d, vb.mem.vram) + at, span, w, why)) return false;
            for (uint32_t j = 0; j < 4; ++j) abi::wr_le32(t + 16 * i + 4 * j, w[j]);
        } else {
            auto* dst = f.alloc(16, mc, 16);
            if (!dst || io.index >= P::kMaxAttribs) return false;
            for (uint32_t j = 0; j < 4; ++j) abi::wr_le32(dst + 4 * j, st.attrib_value[io.index][j]);
            raw_descriptor(f.d.isa, t + 16 * i, mc, 16);
        }
    }
    return true;
}

// T# and S# of every sampler unit for a stage, kImageStride bytes apart.
bool images(Frame& f, const P::State& st, uint32_t stage, const S::Module& ir, uint64_t& table,
            bool needs_mip_table = true) {
    table = 0;
    if (stage == 0 && ir.samplers.empty()) return true;
    uint32_t units = 1;
    for (const auto& s : ir.samplers)
        if (s.unit + 1u > units) units = s.unit + 1;
    auto* t = f.alloc(uint64_t{kImageStride} * units, table);
    if (!t) return false;
    __builtin_memset(t, 0, kImageStride * units);
    for (const auto& s : ir.samplers) {
        const auto& b = st.tex[stage][s.unit];
        if (!b.bound()) continue;
        ImageView v;
        uint32_t samp[4];
        if (s.target == S::TexTarget::k2DMS && linear_ms_plane(f.d, b.tex, v.words)) {
            for (uint32_t i = 0; i < 8; ++i) abi::wr_le32(t + kImageStride * s.unit + i * 4, v.words[i]);
            continue;
        }
        if (s.target == S::TexTarget::kBuffer) {
            if (!texel_buffer(f.d, b.tex, samp)) return false;
            for (uint32_t i = 0; i < 4; ++i) abi::wr_le32(t + kImageStride * s.unit + i * 4, samp[i]);
            continue;
        }
        const char* why;
        if (!image_descriptor(f.d.isa, b.tex, vram_mc(f.d, b.tex.mem.vram), v, why) ||
            !sampler_descriptor(f.d.isa, b, samp, why, true)) return false;
        if ((samp[3] >> 30) == 3) {
            // Keep each stage's integer border bits alive through the draw fence.
            if (!f.borders) f.borders = f.alloc(P::kStages * P::kMaxUnits * 16, f.border_mc);
            if (!f.borders) return false;
            const uint32_t slot = stage * P::kMaxUnits + s.unit;
            uint32_t bits[4];
            __builtin_memcpy(bits, b.samp.border, sizeof(bits));
            for (unsigned i = 0; i < 4; ++i) abi::wr_le32(f.borders + slot * 16 + i * 4, bits[i]);
            samp[3] |= slot;
        }
        uint8_t* dst = t + kImageStride * s.unit;
        for (uint32_t i = 0; i < 8; ++i) abi::wr_le32(dst + 4 * i, v.words[i]);
        for (uint32_t i = 0; i < 4; ++i) abi::wr_le32(dst + 32 + 4 * i, samp[i]);
        const uint32_t last = b.tex.max_level < b.tex.levels - 1 ? b.tex.max_level : b.tex.levels - 1;
        if (needs_mip_table && b.tex.samples <= 1 && last > b.tex.base_level) {
            const uint32_t count = last - b.tex.base_level + 1u;
            uint64_t mip_mc = 0;
            uint8_t* mt = f.alloc(32u + 32u * count, mip_mc, 64);
            if (!mt) return false;
            auto mdim = [](uint32_t n, uint32_t l) { return (n >> l) ? (n >> l) : 1u; };
            const uint32_t flags = (count - 1u) | (static_cast<uint32_t>(b.samp.mip) << 4) | (1u << 6);
            abi::wr_le32(mt + 0, gpu::fmath::bits(b.samp.min_lod));
            abi::wr_le32(mt + 4, gpu::fmath::bits(b.samp.max_lod));
            abi::wr_le32(mt + 8, gpu::fmath::bits(b.samp.lod_bias));
            abi::wr_le32(mt + 12, flags);
            abi::wr_le32(mt + 16, gpu::fmath::bits(static_cast<float>(mdim(b.tex.width, b.tex.base_level))));
            abi::wr_le32(mt + 20, gpu::fmath::bits(static_cast<float>(mdim(b.tex.height, b.tex.base_level))));
            const bool is3d = b.tex.target == abi::PipeTexTarget::k3D;
            abi::wr_le32(mt + 24, gpu::fmath::bits(static_cast<float>(is3d ? mdim(b.tex.depth, b.tex.base_level) : 1u)));
            abi::wr_le32(mt + 28, 0);
            for (uint32_t k = 0; k < count; ++k) {
                P::Texture tk = b.tex;
                tk.base_level = static_cast<uint8_t>(b.tex.base_level + k);
                ImageView vk;
                if (!image_descriptor(f.d.isa, tk, vram_mc(f.d, b.tex.mem.vram), vk, why)) return false;
                for (uint32_t i = 0; i < 8; ++i) abi::wr_le32(mt + 32u + 32u * k + 4 * i, vk.words[i]);
            }
            abi::wr_le32(dst + 48, static_cast<uint32_t>(mip_mc));
            abi::wr_le32(dst + 52, static_cast<uint32_t>(mip_mc >> 32));
            abi::wr_le32(dst + 56, flags);
            abi::wr_le32(dst + 60, inverse_aniso_squared(samp[0]));
        }
    }
    return true;
}

// Index data: resident 16/32-bit indices directly, otherwise rewritten with
// the base vertex applied. Returns the vertex base the descriptors add.
bool indices(Frame& f, const P::State& st, const P::Draw& draw, DrawState& s, int64_t& base) {
    const auto& ib = st.ib;
    const uint32_t n = ib.index_bytes;
    base = draw.indexed ? draw.base_vertex : draw.first;
    if (!draw.indexed) return true;
    const uint64_t first = uint64_t{draw.first} * n;
    if ((n != 1 && n != 2 && n != 4) || first > ib.mem.size || uint64_t{draw.count} * n > ib.mem.size - first) return false;
    s.restart = ib.restart;
    if (n != 1 && !((ib.mem.vram + first) & (n - 1)) &&
        (draw.base_vertex >= 0 || f.d.isa == Isa::kGfx103)) {
        // A negative base cannot move a V# before its buffer. Apply it in
        // GE_INDX_OFFSET instead, keeping the original descriptor bounds.
        // VertexID already includes this offset, so inputs must add zero.
        if (draw.base_vertex < 0) {
            s.base_vertex = draw.base_vertex;
            ++f.d.negative_base_draws;
            base = 0;
        }
        s.index_mc = vram_mc(f.d, ib.mem.vram) + first;
        s.index_bytes = n;
        s.restart_index = n == 2 ? ib.restart_index & 0xffffu : ib.restart_index;
        return true;
    }
    // Rewriting indices reads VRAM on the CPU, including any queued uploads.
    if (f.d.gfx.overlaps(ib.mem.vram + first, uint64_t{draw.count} * n) &&
        !gfx_ring_wait_idle(f.d, f.d.gfx)) return false;
    // Rewrite: apply a negative base vertex, widen 8-bit indices.
    f.d.rewritten_indices += draw.count;
    const auto* src = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(host_address(f.d, ib.mem.vram))) + first;
    const uint32_t restart = ib.restart_index;
    s.index_bytes = 4;
    s.restart_index = ~0u;
    auto* dst = f.alloc(uint64_t{draw.count} * 4, s.index_mc);
    if (!dst) return false;
    for (uint32_t i = 0; i < draw.count; ++i, src += n) {
        const uint32_t raw = n == 1 ? *src : n == 2 ? abi::rd_le16(src) : abi::rd_le32(src);
        if (ib.restart && raw == restart) {
            abi::wr_le32(dst + 4 * i, ~0u);
            continue;
        }
        const int64_t id = int64_t{raw} + draw.base_vertex;
        // Negative vertices are undefined in GL and Vulkan: fetch vertex 0.
        abi::wr_le32(dst + 4 * i, id < 0 ? 0 : static_cast<uint32_t>(id));
    }
    base = 0;
    return true;
}

constexpr uint32_t stencil_bytes_1x(uint32_t w, uint32_t h) {
    return ((w + 255u) >> 8) * ((h + 255u) >> 8) * 65536u;
}

// Linear depth stays in native tiles at the start of the render arena while
// only this backend touches it; every other access resolves it first.
uint32_t depth_reserve(const Device& d) {
    if (!d.cached_z.valid()) return 0;
    DepthLayout l;
    if (!l.init(d.isa, d.read(d.regs.gb_addr_config), d.cached_z.width, d.cached_z.height)) return d.render_bytes;
    return l.bytes + (d.cached_s.valid() ? stencil_bytes_1x(d.cached_z.width, d.cached_z.height) : 0u);
}

struct StencilLoadCache {
    Isa isa = Isa::kGfx103;
    bool built = false;
    PixelShader ps;
    uint64_t mc = 0;
    uint32_t gen = 0;
};
StencilLoadCache g_stencil_load{};

// Load 1x linear stencil (Z24_S8 byte 3 or Z32F_S8X24 byte 4) into SW_64KB_Z_X via 1 clear + 8 bit-mask passes.
bool stencil_load_1x(Device& d, const P::Surface& zs, uint32_t tiled_offset) {
    if (!d.gfx.ready || d.solid.vs.empty() || d.solid.ps.empty()) return false;
    const bool wide = zs.fmt == F::kZ32FloatS8X24Uint;
    if (!wide && zs.fmt != F::kZ24UnormS8Uint) return false;
    if (g_stencil_load.isa != d.isa) { g_stencil_load = {}; g_stencil_load.isa = d.isa; }
    if (!g_stencil_load.built) {
        S::Module ir;
        ir.stage = S::Stage::kFragment;
        ir.cbuf(0, 1);
        ir.sbuf(0, false);
        const auto fc = ir.input(S::Sem::kFragCoord);
        const auto param = [](uint8_t c) { return S::csrc(0, 0, S::swz_rep(c)); };
        const auto imm = [&](uint32_t n) { return S::msrc(ir.imm_u(n, 0, 0, 0)); };
        const auto reg = [](uint32_t r) { return S::rdst(r, 1); };
        const auto x = ir.temp(), y = ir.temp(), addr = ir.temp(), tmp = ir.temp(), val = ir.temp();
        ir.emit(S::Op::kF2U, reg(x), S::isrc(fc, S::swz_rep(0)));
        ir.emit(S::Op::kF2U, reg(y), S::isrc(fc, S::swz_rep(1)));
        ir.emit(S::Op::kIMul, reg(addr), S::rsrc(y), param(0));
        ir.emit(S::Op::kShl, reg(tmp), S::rsrc(x), param(1)); // 2 for Z24_S8, 3 for Z32F_S8X24
        ir.emit(S::Op::kIAdd, reg(addr), S::rsrc(addr), S::rsrc(tmp));
        ir.emit(S::Op::kIAdd, reg(addr), S::rsrc(addr), param(3)); // 0 for Z24_S8, 4 for Z32F_S8X24
        ir.emit(S::Op::kLdG, reg(val), S::rsrc(addr));
        ir.emit(S::Op::kAnd, reg(val), S::rsrc(val), param(2)); // bit mask (1 << (24+b) or 1 << b)
        ir.emit(S::Op::kIEq, reg(tmp), S::rsrc(val), imm(0));
        ir.emit(S::Op::kKill, S::Dst{}, S::rsrc(tmp));
        const auto out = ir.output(S::Sem::kColor, 0);
        ir.emit(S::Op::kMov, S::odst(out), S::msrc(ir.imm_f(0, 0, 0, 0)));
        if (ir.failed() || !compile_pixel(d.isa, ir, PixelKey{}, g_stencil_load.ps)) return false;
        g_stencil_load.built = true;
    }
    if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
        !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen) ||
        !upload(d, g_stencil_load.ps.fs.code, g_stencil_load.mc, g_stencil_load.gen) ||
        d.solid_vs_gen != d.code_gen || d.solid_ps_gen != d.code_gen) {
        if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
            !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen) ||
            !upload(d, g_stencil_load.ps.fs.code, g_stencil_load.mc, g_stencil_load.gen))
            return false;
    }
    const uint32_t sb = stencil_bytes_1x(zs.width, zs.height);
    const uint32_t reserve = (tiled_offset - d.render) + sb;
    Frame f{d, reserve};
    uint64_t v_mc = 0, sb_mc = 0;
    uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
    uint8_t* sbp = f.alloc(16u * P::kMaxGfxStorageBufs, sb_mc, 256);
    if (!vp || !sbp) return false;
    const float fw = static_cast<float>(zs.width), fh = static_cast<float>(zs.height);
    const float verts[6][8] = {
        {0, 0, 0, 1, 0, 0, 0, 0}, {fw, 0, 0, 1, 0, 0, 0, 0}, {fw, fh, 0, 1, 0, 0, 0, 0},
        {0, 0, 0, 1, 0, 0, 0, 0}, {fw, fh, 0, 1, 0, 0, 0, 0}, {0, fh, 0, 1, 0, 0, 0, 0},
    };
    __builtin_memcpy(vp, verts, sizeof verts);
    __builtin_memset(sbp, 0, 16u * P::kMaxGfxStorageBufs);
    raw_descriptor(d.isa, sbp, vram_mc(d, zs.mem.vram), static_cast<uint32_t>(zs.mem.size));
    // Pass 0: clear tiled S8 to 0
    {
        DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
        s.width = zs.width, s.height = zs.height, s.x1 = zs.width, s.y1 = zs.height;
        s.ntargets = 1, s.shader_mask = 15;
        s.stencil = d.mc + tiled_offset, s.stencil_en = true;
        s.st_front = s.st_back = {abi::PipeCompare::kAlways, abi::PipeStencilOp::kReplace,
                                  abi::PipeStencilOp::kReplace, abi::PipeStencilOp::kReplace, 0, 0xff, 0xff};
        s.vs = d.solid_vs_mc, s.ps = d.solid_ps_mc, s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
        s.vs_user_count = 4, s.vs_vgprs = 16, s.ps_vgprs = 8;
        if (!vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
        if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
    }
    // Passes 1..8: set each bit b = 0..7
    const uint32_t shift = wide ? 3u : 2u, byte_off = wide ? 4u : 0u;
    for (uint32_t b = 0; b < 8u; ++b) {
        uint64_t cb_mc = 0, cbt_mc = 0;
        uint8_t* cp = f.alloc(16, cb_mc, 16);
        uint8_t* cbt = f.alloc(16u * P::kMaxCbufs, cbt_mc, 256);
        if (!cp || !cbt) return false;
        abi::wr_le32(cp + 0, zs.pitch);
        abi::wr_le32(cp + 4, shift);
        abi::wr_le32(cp + 8, wide ? (1u << b) : (1u << (24u + b)));
        abi::wr_le32(cp + 12, byte_off);
        __builtin_memset(cbt, 0, 16u * P::kMaxCbufs);
        raw_descriptor(d.isa, cbt, cb_mc, 16);
        DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
        s.width = zs.width, s.height = zs.height, s.x1 = zs.width, s.y1 = zs.height;
        s.ntargets = 1, s.shader_mask = 15;
        s.stencil = d.mc + tiled_offset, s.stencil_en = true;
        s.st_front = s.st_back = {abi::PipeCompare::kAlways, abi::PipeStencilOp::kKeep,
                                  abi::PipeStencilOp::kReplace, abi::PipeStencilOp::kReplace, 0xff, 0xff, static_cast<uint8_t>(1u << b)};
        s.vs = d.solid_vs_mc, s.ps = g_stencil_load.mc, s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
        s.vs_user_count = 4, s.vs_vgprs = 16;
        if (!vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
        s.ps_user[2] = static_cast<uint32_t>(cbt_mc), s.ps_user[3] = static_cast<uint32_t>(cbt_mc >> 32);
        s.ps_user[4] = gpu::fmath::bits(1.0f), s.ps_user[5] = 0;
        s.ps_user[6] = static_cast<uint32_t>(sb_mc), s.ps_user[7] = static_cast<uint32_t>(sb_mc >> 32);
        s.ps_user_count = kPixelUserSgprs;
        s.ps_general = true, s.ps_vgprs = g_stencil_load.ps.fs.num_vgprs, s.ps_input_ena = g_stencil_load.ps.input_ena;
        s.col_format = g_stencil_load.ps.col_format, s.z_format = g_stencil_load.ps.z_format;
        s.db_shader = g_stencil_load.ps.db_control | (1u << 9) | (1u << 10); // LATE_Z | KILL_ENABLE | EXEC_ON_HIER_FAIL | EXEC_ON_NOOP
        s.vs_params = 0, s.ps_params = 0;
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
        if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
    }
    return true;
}

// DB uses one slice index for both planes, but their base addresses are independent.
bool bind_ms_zs(Device& d, const P::State& st, DrawState& s, uint32_t layer, bool stencil) {
    const auto& z = st.zs;
    MsLayout ml;
    if (!ms_surf_ok(d, z, s.samples, ml, true)) return false;
    const uint64_t base = ml.align_mc(vram_mc(d, z.mem.vram));
    s.depth = ml.depth ? base : 0;
    s.stencil = ml.stencil ? base + ml.s_off : 0;
    s.z_format_db = ml.db_fmt;
    s.z_slice_start = s.z_slice_max = static_cast<uint16_t>(z.layer + layer);
    if (stencil && st.stencil.valid()) {
        const auto& a = st.stencil;
        if (a.layer != z.layer || !ms_surf_ok(d, a, s.samples, ml, true) || !ml.stencil) return false;
        s.stencil = ml.align_mc(vram_mc(d, a.mem.vram)) + ml.s_off;
    }
    return true;
}

bool acquire_planes(Device& d, const P::Surface& z, const P::Surface& sten, uint32_t layer, bool stencil, bool replace_stencil) {
    auto slice = [layer](P::Surface t) {
        const uint64_t off = uint64_t{t.layer_stride} * layer;
        t.mem.vram += off, t.mem.size -= off, t.layers = 1;
        return t;
    };
    const auto zs = host_surface(d, slice(z));
    DepthLayout layout;
    const uint32_t sb = stencil ? stencil_bytes_1x(zs.width, zs.height) : 0;
    if (!layout.init(d.isa, d.read(d.regs.gb_addr_config), zs.width, zs.height) ||
        layout.bytes + sb > d.render_bytes / 2 || !depth_acquire(d, zs, layout)) return false;
    if (!stencil) return true;

    const auto src = slice(sten);
    const auto host = host_surface(d, src);
    const auto& cached = d.cached_s;
    if (!cached.valid() || cached.mem.vram != host.mem.vram || cached.mem.size != host.mem.size ||
        cached.fmt != host.fmt || cached.pitch != host.pitch) {
        const uint32_t off = d.render + layout.bytes;
        if (!stencil_resolve(d)) return false;
        // The new tiles may overlap earlier draw descriptors. A full
        // unmasked clear can skip the nine passes to import old bytes.
        if ((d.frame_used > layout.bytes || d.gfx.wptr != d.gfx.done_wptr) && !gfx_ring_wait_idle(d, d.gfx))
            return false;
        if (!replace_stencil && !stencil_load_1x(d, src, off)) return false;
        d.s_offset = off, d.cached_s = host;
    }
    return true;
}

bool acquire_linear_zs(Device& d, const P::State& st, uint32_t layer, bool stencil, bool replace_stencil = false) {
    return acquire_planes(d, st.zs, P::stencil_target(st), layer, stencil, replace_stencil);
}

bool bind_draw_zs(Device& d, const P::State& st, DrawState& s, uint32_t layer) {
    if (s.samples > 1) {
        if (!bind_ms_zs(d, st, s, layer, st.ds.stencil)) return false;
    } else {
        if (!acquire_linear_zs(d, st, layer, st.ds.stencil)) return false;
        s.depth = d.mc + d.render;
        if (st.ds.stencil) s.stencil = d.mc + d.s_offset;
    }
    s.stencil_en = st.ds.stencil;
    if (s.stencil_en) {
        auto sf = [](const P::Stencil& f) {
            return DrawState::StencilFace{f.func, f.fail, f.zfail, f.zpass, f.ref, f.mask, f.writemask};
        };
        s.st_front = sf(st.ds.front);
        s.st_back = sf(st.ds.back);
    }
    s.depth_func = st.ds.depth_func;
    s.depth_write = st.ds.depth_write;
    s.depth_test = st.ds.depth_test;
    s.depth_bounds = st.ds.bounds;
    s.zmin = st.ds.zmin, s.zmax = st.ds.zmax;
    return true;
}

void overlap_resolve(Device& d, uint64_t off, uint64_t size) {
    if (size && depth_overlaps(d, static_cast<uintptr_t>(host_address(d, off)), size)) (void)depth_resolve(d);
}

// A streamed upload can proceed while earlier draws use disjoint bytes.
// For indexed draws the client-provided index bounds are only hints.
void track_draw(GfxRing& ring, const P::State& st, const P::Draw& draw) {
    auto track = [&](const P::Mem& m) { ring.track(m.vram, m.size); };
    track(st.color[0].mem);
    if (st.zs.valid()) track(st.zs.mem);
    if (st.stencil.valid()) track(st.stencil.mem);
    for (uint32_t stage = 0; stage < 2; ++stage) {
        const auto& ir = *(stage ? st.fs_ir : st.vs_ir);
        for (const auto& smp : ir.samplers) track(st.tex[stage][smp.unit].tex.mem);
        for (const auto& u : ir.cbufs) track(st.cb[stage][u.binding].mem);
    }
    if (draw.indexed) {
        const uint64_t bytes = st.ib.index_bytes;
        ring.track(st.ib.mem.vram + bytes * draw.first, bytes * draw.count);
    }
    for (uint32_t a = 0; a < st.nattrib; ++a) {
        const auto& attr = st.attrib[a];
        const auto& vb = st.vb[attr.slot];
        if (draw.indexed || vb.divisor) {
            track(vb.mem);
            continue;
        }
        const uint64_t first = uint64_t{draw.first} * vb.stride + attr.offset;
        if (first >= vb.mem.size) continue;
        const uint64_t size = uint64_t{draw.count - 1} * vb.stride + P::fmt_info(attr.fmt).bytes;
        ring.track(vb.mem.vram + first, size < vb.mem.size - first ? size : vb.mem.size - first);
    }
}

bool draw(FbDev* self, P::State& st, const P::Draw& draw) {
    auto& d = *reinterpret_cast<Device*>(self);
    Plan pl;
    if (!g_pending.take(st, draw, pl) || !d.gfx.ready) {
        if (const char* why = plan_draw(d, st, draw, pl)) {
            self->pipe_reason = why;
            return false;
        }
    }
    if (pl.compute_capture) {
        uint32_t written[S::kMaxVertexStreams]{};
        if (!stream_draw(d, st, draw, written)) return false;
        for (uint32_t i = 0; i < S::kMaxVertexStreams; ++i)
            st.so.vertices[i] = (st.so.append ? st.so.vertices[i] : 0) + written[i];
        return true;
    }
    if (pl.noop || !draw.count || !draw.instances) {
        ++d.hw_noop;
        return true;
    }
    if (pl.sw_geom) {
        // Rasterize clip-space spans from compute capture or the software geometry stages.
        if (d.z_dirty || d.s_dirty) (void)depth_resolve(d);
        if (!gfx_ring_wait_idle(d, d.gfx)) return false;
        d.invalidate();
        auto* ps = const_cast<PsVariant*>(pl.ps);
        const auto& pso = ps->ps;
        const uint32_t nparams = static_cast<uint32_t>(pso.params.size());
        gpu::sw::GeomBatch batch;
        batch.nparams = nparams;
        batch.params = pso.params.data();
        HostBindings host;
        if (st.so.nbuf) {
            if (d.z_dirty || d.s_dirty) return false;
            if (!patch_stream(d, st, draw, batch.params, nparams, &batch)) return false;
            const auto& stream = batch.stats.stream[0];
            d.prims_written[0] += stream.written;
            st.so.vertices[0] = (st.so.append ? st.so.vertices[0] : 0) + stream.vertices;
        } else if (!host.resolve_geometry(d.base, st) ||
            !gpu::sw::prepare_geometry(host.copy ? nullptr : reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(d.base.pixels)),
                                       host.copy ? UINT64_MAX : d.base.vram_bytes, host.copy ? *host.copy : st, draw, batch)) {
            self->pipe_reason = "geometry stage";
            return false;
        }
        d.gs_invocations += batch.stats.stat(abi::PipeQueryType::kGsInvocations);
        d.gs_prims += batch.stats.stat(abi::PipeQueryType::kGsPrims);
        d.tcs_patches += batch.stats.stat(abi::PipeQueryType::kTcsPatches);
        d.tes_invocations += batch.stats.stat(abi::PipeQueryType::kTesInvocations);
        d.prims_generated[0] += batch.stats.stream[0].generated;
        d.flush();
        if (st.rs.flags & abi::kPipeRsDiscard) {
            d.ia_verts_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaVertices));
            d.ia_prims_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaPrims));
            d.vs_inv_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kVsInvocations));
            ++d.hw_draws;
            return true;
        }
        if (batch.spans.empty() || batch.verts.empty()) {
            d.ia_verts_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaVertices));
            d.ia_prims_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaPrims));
            d.vs_inv_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kVsInvocations));
            ++d.hw_noop;
            return true;
        }
        // Reserve both tile planes before allocating the span vertices.
        if (pl.depth && pl.samples == 1 && !acquire_linear_zs(d, st, 0, st.ds.stencil)) return false;
        if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) || !upload(d, pl.pt_vs->vs.code, pl.pt_vs->mc, pl.pt_vs->gen) ||
            ps->gen != d.code_gen) {
            if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) || !upload(d, pl.pt_vs->vs.code, pl.pt_vs->mc, pl.pt_vs->gen)) {
                self->pipe_reason = "shader too large";
                return false;
            }
        }
        const uint32_t vstride = (nparams + 1u) * 16u;
        const uint64_t vbytes = batch.verts.size() * 4u;
        Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
        uint64_t v_mc = 0, ps_cb = 0, ps_sb = 0, img = 0;
        uint8_t* vp = f.alloc(vbytes, v_mc, 256);
        if (!vp || !constants(f, st, 1, *st.fs_ir, ps_cb) ||
            !storage_bufs(f, st, 1, *st.fs_ir, ps->imgs, ps_sb) || !images(f, st, 1, *st.fs_ir, img, ps->ps.fs.needs_mip_table)) {
            self->pipe_reason = "draw memory";
            return false;
        }
        __builtin_memcpy(vp, batch.verts.data(), vbytes);
        uint32_t max_layers = UINT32_MAX;
        for (uint32_t i = 0; i < pl.ntargets; ++i)
            if (st.color[i].valid() && st.color[i].layers < max_layers) max_layers = st.color[i].layers;
        if (pl.depth && st.zs.layers < max_layers) max_layers = st.zs.layers;
        if (max_layers == UINT32_MAX) max_layers = 1u;

        const auto rows = P::coord_rows(st.rs.flags, st.rs.coord_row, pl.height);
        uint64_t hw_verts = 0, hw_prims = 0;
        for (const auto& sp : batch.spans) {
            if (!sp.count || sp.layer >= max_layers) continue;
            const auto& vw = P::view(st, sp.view);
            const auto& vport = vw.vp;
            DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
            s.width = pl.width, s.height = pl.height;
            s.samples = pl.samples;
            s.msaa_en = pl.samples > 1 && (st.rs.flags & abi::kPipeRsMultisample);
            s.sample_mask = st.ms.mask;
            const bool int0 = pl.ntargets && st.color[0].valid() && P::fmt_is_integer(st.color[0].fmt);
            s.alpha_to_cov = st.ms.alpha_to_coverage && !int0 && (!pl.ntargets || (st.blend[0].color_mask & 15) != 0);
            if (pl.depth && !bind_draw_zs(d, st, s, sp.layer)) return false;
            uint64_t in_table = 0;
            uint8_t* it = f.alloc(16u * (nparams + 1u), in_table, 256);
            if (!it) return false;
            const uint64_t span_mc = v_mc + uint64_t{sp.first} * vstride;
            const uint64_t span_bytes = uint64_t{sp.count} * vstride;
            for (uint32_t k = 0; k <= nparams; ++k) {
                uint32_t w[4];
                const char* why = nullptr;
                if (!vertex_descriptor(d.isa, F::kR32G32B32A32Float, vstride, span_mc + k * 16u, span_bytes - k * 16u, w, why))
                    return false;
                for (uint32_t j = 0; j < 4; ++j) abi::wr_le32(it + k * 16u + j * 4u, w[j]);
            }
            s.vs = pl.pt_vs->mc, s.ps = ps->mc;
            s.vs_user[0] = static_cast<uint32_t>(in_table), s.vs_user[1] = static_cast<uint32_t>(in_table >> 32);
            s.vs_user[2] = 0, s.vs_user[3] = 0;
            s.vs_user_count = 4;
            s.vs_vgprs = pl.pt_vs->vs.num_vgprs < 8u ? 8u : pl.pt_vs->vs.num_vgprs;
            s.ps_user[0] = static_cast<uint32_t>(img), s.ps_user[1] = static_cast<uint32_t>(img >> 32);
            s.ps_user[2] = static_cast<uint32_t>(ps_cb), s.ps_user[3] = static_cast<uint32_t>(ps_cb >> 32);
            s.ps_user[4] = gpu::fmath::bits(rows.scale), s.ps_user[5] = gpu::fmath::bits(rows.offset);
            s.ps_user[6] = static_cast<uint32_t>(ps_sb), s.ps_user[7] = static_cast<uint32_t>(ps_sb >> 32);
            s.ps_user[8] = (sp.layer & 0xffffu) | (sp.view << 16);
            s.ps_user_count = kPixelUserSgprs;
            s.ps_general = true, s.ps_vgprs = pso.fs.num_vgprs, s.ps_input_ena = pso.input_ena;
            s.sample_shading = pso.per_sample || st.ms.per_sample(pl.samples);
            s.col_format = pso.col_format, s.z_format = pso.z_format, s.db_shader = pso.db_control;
            s.vs_params = s.ps_params = nparams;
            for (uint32_t p = 0; p < nparams; ++p) {
                if (st.fs_ir->inputs[pso.params[p]].sem == S::Sem::kPointCoord) {
                    s.point_sprite = true;
                    s.sprite_lower_left = st.rs.flags & abi::kPipeRsPointSpriteLowerLeft;
                    s.ps_input_cntl[p] = (1u << 17) | 0x20u;
                } else s.ps_input_cntl[p] = p | (uint32_t{pso.flat[p]} << 10);
            }
            s.ntargets = pl.ntargets ? pl.ntargets : 1;
            s.shader_mask = 0;
            bool logic = false;
            for (uint32_t i = 0; i < pl.ntargets; ++i) {
                const auto& c = st.color[i];
                if (!c.valid()) continue;
                const FormatInfo* fi;
                target_format(c.fmt, fi);
                auto& t = s.targets[i];
                const bool exported = pso.mrt_mask >> i & 1;
                if (pl.samples > 1) {
                    MsLayout ml;
                    ms_layout(c.fmt, pl.samples, c.tex_width, c.tex_height, c.depth, ml);
                    t.mc = ml.align_mc(vram_mc(d, c.mem.vram));
                    t.slice_start = t.slice_max = static_cast<uint16_t>(c.layer + sp.layer);
                    t.pitch = 0, t.sw_mode = static_cast<uint8_t>(ml.sw_mode);
                } else {
                    t.mc = vram_mc(d, c.mem.vram) + uint64_t{c.layer_stride} * sp.layer, t.pitch = c.pitch;
                }
                t.bytes = P::fmt_info(c.fmt).bytes;
                t.format = fi->cb, t.number = fi->number, t.swap = fi->swap;
                t.mask = exported ? st.blend[i].color_mask & 15 : 0;
                const char* why;
                if (!P::fmt_is_integer(c.fmt) && !st.blend[i].logic) blend_control(d.isa, st.blend[i], t.blend, why);
                logic |= st.blend[i].logic;
                if (exported) s.shader_mask |= 15u << (4 * i);
            }
            if (pl.ntargets && st.color[0].valid() && !P::fmt_is_integer(st.color[0].fmt) && !st.blend[0].logic &&
                st.blend[0].dual_source()) {
                s.dual_source = true;
                if (pso.mrt_mask & 2u) s.shader_mask |= 15u << 4;
                if (!(pso.mrt_mask & 3u)) s.targets[0].mask = 0;
            }
            if (logic) s.rop3 = rop3(st.blend[0].logic_op);
            for (uint32_t c = 0; c < 4; ++c) s.blend_color[c] = st.blend_color[c];
            s.native_vs = true;
            s.prim = sp.prim;
            s.vertices = sp.count;
            s.instances = 1;
            s.cull = st.rs.cull;
            s.front_ccw = st.rs.flags & abi::kPipeRsFrontCcw;
            s.half_z = st.rs.flags & abi::kPipeRsClipHalfZ;
            s.flat_first = st.rs.flags & abi::kPipeRsFlatFirst;
            s.depth_clamp = st.rs.flags & abi::kPipeRsDepthClamp;
            s.count_samples = st.count_samples;
            s.poly_front = st.rs.poly_front, s.poly_back = st.rs.poly_back;
            auto face_off = [&](abi::PipePolyMode m) {
                const uint32_t f = m == abi::PipePolyMode::kFill ? abi::kPipeRsOffsetFill
                                   : m == abi::PipePolyMode::kLine ? abi::kPipeRsOffsetLine : abi::kPipeRsOffsetPoint;
                return (st.rs.flags & f) != 0u;
            };
            s.offset_front = face_off(st.rs.poly_front);
            s.offset_back = face_off(st.rs.poly_back);
            if (s.offset_front || s.offset_back) {
                const bool zfloat = st.zs.valid() && st.zs.fmt == F::kZ32Float;
                s.offset_float = zfloat;
                s.offset_db_bits = zfloat ? 23u : (st.zs.valid() && st.zs.fmt == F::kZ16Unorm) ? 16u : 24u;
                s.offset_factor = st.rs.offset_factor;
                s.offset_units = st.rs.offset_units * (zfloat ? 1.0f : 2.0f);
                s.offset_clamp = st.rs.offset_clamp;
            }
            s.point_size = sp.prim == abi::PipePrim::kPoints ? sp.point_size : st.rs.point_size;
            s.line_width = st.rs.line_width;
            s.vp_x = vport.x, s.vp_y = vport.y, s.vp_w = vport.w, s.vp_h = vport.h;
            s.vp_near = vport.znear, s.vp_far = vport.zfar;
            s.x0 = 0, s.y0 = 0, s.x1 = s.width, s.y1 = s.height;
            if (vw.scissor_en) {
                const auto& r = vw.scissor;
                if (r.x >= s.width || r.y >= s.height || !r.w || !r.h) continue;
                s.x0 = r.x, s.y0 = r.y;
                if (r.w < s.width - r.x) s.x1 = r.x + r.w;
                if (r.h < s.height - r.y) s.y1 = r.y + r.h;
            }
            uint32_t cmd[kDrawMaxDw];
            s.border_mc = f.border_mc;
            const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
            if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
            hw_verts += sp.count;
            hw_prims += sp.prim == abi::PipePrim::kPoints ? sp.count
                        : sp.prim == abi::PipePrim::kLines ? sp.count / 2u : sp.count / 3u;
            if (pl.depth && pl.samples == 1) {
                if (s.depth_write) d.z_dirty = true;
                if (s.stencil_en && (st.ds.front.writemask || st.ds.back.writemask)) d.s_dirty = true;
            }
        }
        d.ia_verts_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaVertices)) - static_cast<int64_t>(hw_verts);
        d.ia_prims_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kIaPrims)) - static_cast<int64_t>(hw_prims);
        d.vs_inv_adj += static_cast<int64_t>(batch.stats.stat(abi::PipeQueryType::kVsInvocations)) - static_cast<int64_t>(hw_verts);
        ++d.hw_draws;
        return true;
    }
    // Memory the draw reads or writes other than its own depth buffer.
    if (st.so.nbuf) overlap_resolve(d, st.so.buf[0].mem.vram, st.so.buf[0].mem.size);
    for (uint32_t i = 0; i < pl.ntargets; ++i)
        if (st.color[i].valid()) overlap_resolve(d, st.color[i].mem.vram, st.color[i].mem.size);
    for (uint32_t stg = 0; stg < 2; ++stg) {
        const auto& ir = *(stg ? st.fs_ir : st.vs_ir);
        for (const auto& smp : ir.samplers) overlap_resolve(d, st.tex[stg][smp.unit].tex.mem.vram, st.tex[stg][smp.unit].tex.mem.size);
        for (const auto& sb : ir.sbufs) overlap_resolve(d, st.gfx_sbuf[stg][sb.binding].vram, st.gfx_sbuf[stg][sb.binding].size);
        for (const auto& im : ir.images) overlap_resolve(d, st.gfx_img[stg][im.unit].tex.mem.vram, st.gfx_img[stg][im.unit].tex.mem.size);
    }
    for (uint32_t a = 0; a < st.nattrib; ++a) overlap_resolve(d, st.vb[st.attrib[a].slot].mem.vram, st.vb[st.attrib[a].slot].mem.size);
    if (draw.indexed) overlap_resolve(d, st.ib.mem.vram, st.ib.mem.size);
    DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
    s.width = pl.width, s.height = pl.height;
    s.samples = pl.samples;
    s.msaa_en = pl.samples > 1 && (st.rs.flags & abi::kPipeRsMultisample);
    s.sample_mask = st.ms.mask;
    const bool int0 = pl.ntargets && st.color[0].valid() && P::fmt_is_integer(st.color[0].fmt);
    s.alpha_to_cov = st.ms.alpha_to_coverage && !int0 && (!pl.ntargets || (st.blend[0].color_mask & 15) != 0);
    if (pl.depth && !bind_draw_zs(d, st, s, 0)) return false;
    Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
    auto* ps = const_cast<PsVariant*>(pl.ps);
    auto* vs = const_cast<VsVariant*>(pl.vs);
    TessEntry* te = pl.tess;
    GsEntry* ge = pl.gs;
    int64_t base;
    uint64_t in_table, vs_cb, ps_cb, vs_sb = 0, ps_sb = 0, vs_img = 0, img = 0;
    if (pl.hw_tess && d.tess_rings_dirty) {
        s.tess_rings_init = true;
        s.tf_ring_mc = d.mc + d.tess_off + d.tess_bytes;
        s.tf_ring_dw = d.tf_bytes / 4u;
        // GFX10.3 encodes the number of 8K-dword off-chip buffers minus one.
        s.hs_offchip_param = d.tess_bytes / (32u << 10) - 1u;
    }
    if (pl.hw_gs) {
        auto upload_gs_all = [&]() {
            if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) ||
                !upload(d, ge->esgs.code, ge->esgs_mc, ge->esgs_gen) ||
                !upload(d, ge->copy_vs.code, ge->copy_mc, ge->copy_gen) ||
                (ge->has_tess && !upload(d, ge->lshs.code, ge->hs_mc, ge->hs_gen)))
                return false;
            return ps->gen == d.code_gen && ge->esgs_gen == d.code_gen && ge->copy_gen == d.code_gen &&
                   (!ge->has_tess || ge->hs_gen == d.code_gen);
        };
        if (!upload_gs_all() && !upload_gs_all()) {
            self->pipe_reason = "shader too large";
            return false;
        }
        uint64_t hs_cb = 0, tes_cb = 0, gs_cb = 0, ring_tab = 0, gsvs_tab = 0;
        uint8_t* gt = f.alloc(16u, gsvs_tab, 16u);
        uint8_t* rt = ge->has_tess ? f.alloc(32u, ring_tab, 16u) : nullptr;
        if (!gt || (ge->has_tess && !rt) || !indices(f, st, draw, s, base) || !inputs(f, st, draw, base, in_table) ||
            !constants(f, st, 0, *st.vs_ir, vs_cb) ||
            (ge->has_tess && (!constants(f, st, P::kStageTcs, *st.tcs_ir, hs_cb) ||
                              !constants(f, st, P::kStageTes, *st.tes_ir, tes_cb))) ||
            !constants(f, st, P::kStageGs, *st.gs_ir, gs_cb) || !constants(f, st, 1, *st.fs_ir, ps_cb) ||
            !storage_bufs(f, st, 1, *st.fs_ir, ps->imgs, ps_sb) || !images(f, st, 1, *st.fs_ir, img, ps->ps.fs.needs_mip_table)) {
            self->pipe_reason = "draw memory";
            return false;
        }
        raw_descriptor(d.isa, gt, d.mc + d.gsvs_off, d.gsvs_bytes);
        if (ge->has_tess) {
            raw_descriptor(d.isa, rt + 0, d.mc + d.tess_off, d.tess_bytes);
            raw_descriptor(d.isa, rt + 16, d.mc + d.tess_off + d.tess_bytes, d.tf_bytes);
            s.tess = true;
            s.hs = ge->hs_mc;
            s.hs_vgprs = ge->lshs.num_vgprs, s.hs_lds_bytes = ge->lshs.lds_bytes;
            s.hs_user[0] = static_cast<uint32_t>(in_table), s.hs_user[1] = static_cast<uint32_t>(in_table >> 32);
            s.hs_user[2] = static_cast<uint32_t>(vs_cb), s.hs_user[3] = static_cast<uint32_t>(vs_cb >> 32);
            s.hs_user[4] = static_cast<uint32_t>(hs_cb), s.hs_user[5] = static_cast<uint32_t>(hs_cb >> 32);
            s.hs_user[6] = static_cast<uint32_t>(ring_tab), s.hs_user[7] = static_cast<uint32_t>(ring_tab >> 32);
            s.hs_user_count = 8;
            s.ls_hs_config = ge->tl.num_patches | (uint32_t{ge->tl.in_cp} << 8) | (uint32_t{ge->tl.out_cp} << 14);
            const auto dom = st.tes_ir->domain;
            const uint32_t t_type = dom == S::Domain::kIsolines ? 0u : dom == S::Domain::kTriangles ? 1u : 2u;
            const uint32_t t_part = st.tes_ir->spacing == S::Spacing::kFractionalOdd ? 2u
                                    : st.tes_ir->spacing == S::Spacing::kFractionalEven ? 3u : 0u;
            const uint32_t t_topo = st.tes_ir->point_mode ? 0u : dom == S::Domain::kIsolines ? 1u : st.tes_ir->ccw ? 2u : 3u;
            s.tf_param = t_type | (t_part << 2) | (t_topo << 5);
            s.gs_user[0] = static_cast<uint32_t>(ring_tab), s.gs_user[1] = static_cast<uint32_t>(ring_tab >> 32);
            s.gs_user[2] = static_cast<uint32_t>(tes_cb), s.gs_user[3] = static_cast<uint32_t>(tes_cb >> 32);
        } else {
            s.gs_user[0] = static_cast<uint32_t>(in_table), s.gs_user[1] = static_cast<uint32_t>(in_table >> 32);
            s.gs_user[2] = static_cast<uint32_t>(vs_cb), s.gs_user[3] = static_cast<uint32_t>(vs_cb >> 32);
        }
        s.gs_user[4] = static_cast<uint32_t>(gs_cb), s.gs_user[5] = static_cast<uint32_t>(gs_cb >> 32);
        s.gs_user[6] = static_cast<uint32_t>(gsvs_tab), s.gs_user[7] = static_cast<uint32_t>(gsvs_tab >> 32);
        s.gs_user_count = 8;
        s.gs = true;
        s.esgs = ge->esgs_mc, s.vs = ge->copy_mc, s.ps = ps->mc;
        s.gs_vgprs = ge->esgs.num_vgprs, s.gs_lds_bytes = ge->esgs.lds_bytes;
        s.gs_invocations = st.gs_ir->gs_invocations;
        s.gs_onchip_cntl = uint32_t{ge->gl.es_verts_per_subgrp} |
                           (uint32_t{ge->gl.gs_prims_per_subgrp} << 11) |
                           (uint32_t{ge->gl.gs_prims_per_subgrp} * s.gs_invocations << 22);
        s.gs_out_prim = st.gs_ir->gs_out == S::GsPrim::kPoints ? 0u : st.gs_ir->gs_out == S::GsPrim::kLines ? 1u : 2u;
        s.esgs_itemsize = ge->gl.esgs_itemsize;
        s.gsvs_itemsize = ge->gl.gsvs_itemsize;
        s.gs_vert_itemsize = ge->gl.gsvs_vert_dw;
        s.gs_max_vert_out = ge->gl.max_verts;
        if (d.gs_rings_dirty) {
            s.gs_rings_init = true;
            s.gsvs_ring_size = d.gsvs_bytes / 256u;
        }
        s.vs_user[0] = static_cast<uint32_t>(gsvs_tab), s.vs_user[1] = static_cast<uint32_t>(gsvs_tab >> 32);
        s.vs_user_count = 2;
        s.vs_vgprs = ge->copy_vs.num_vgprs;
    } else if (pl.hw_tess) {
        if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) ||
            !upload(d, te->lshs.code, te->hs_mc, te->hs_gen) ||
            !upload(d, te->tes.code, te->tes_mc, te->tes_gen) ||
            ps->gen != d.code_gen || te->hs_gen != d.code_gen) {
            if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) ||
                !upload(d, te->lshs.code, te->hs_mc, te->hs_gen) ||
                !upload(d, te->tes.code, te->tes_mc, te->tes_gen)) {
                self->pipe_reason = "shader too large";
                return false;
            }
        }
        uint64_t hs_cb = 0, tes_cb = 0, tes_sb = 0, tes_img = 0, ring_tab = 0;
        uint8_t* rt = f.alloc(32u, ring_tab, 16u);
        if (!rt || !indices(f, st, draw, s, base) || !inputs(f, st, draw, base, in_table) ||
            !constants(f, st, 0, *st.vs_ir, vs_cb) || !constants(f, st, P::kStageTcs, *st.tcs_ir, hs_cb) ||
            !constants(f, st, P::kStageTes, *st.tes_ir, tes_cb) || !constants(f, st, 1, *st.fs_ir, ps_cb) ||
            !storage_bufs(f, st, P::kStageTes, *st.tes_ir, S::LinearImages{}, tes_sb) ||
            !storage_bufs(f, st, 1, *st.fs_ir, ps->imgs, ps_sb) ||
            !images(f, st, P::kStageTes, *st.tes_ir, tes_img) || !images(f, st, 1, *st.fs_ir, img, ps->ps.fs.needs_mip_table)) {
            self->pipe_reason = "draw memory";
            return false;
        }
        raw_descriptor(d.isa, rt + 0, d.mc + d.tess_off, d.tess_bytes);
        raw_descriptor(d.isa, rt + 16, d.mc + d.tess_off + d.tess_bytes, d.tf_bytes);
        s.tess = true;
        s.hs = te->hs_mc, s.vs = te->tes_mc, s.ps = ps->mc;
        s.hs_vgprs = te->lshs.num_vgprs, s.hs_lds_bytes = te->lshs.lds_bytes;
        s.hs_user[0] = static_cast<uint32_t>(in_table), s.hs_user[1] = static_cast<uint32_t>(in_table >> 32);
        s.hs_user[2] = static_cast<uint32_t>(vs_cb), s.hs_user[3] = static_cast<uint32_t>(vs_cb >> 32);
        s.hs_user[4] = static_cast<uint32_t>(hs_cb), s.hs_user[5] = static_cast<uint32_t>(hs_cb >> 32);
        s.hs_user[6] = static_cast<uint32_t>(ring_tab), s.hs_user[7] = static_cast<uint32_t>(ring_tab >> 32);
        s.hs_user_count = 8;
        s.vs_user[0] = static_cast<uint32_t>(ring_tab), s.vs_user[1] = static_cast<uint32_t>(ring_tab >> 32);
        s.vs_user[2] = static_cast<uint32_t>(tes_cb), s.vs_user[3] = static_cast<uint32_t>(tes_cb >> 32);
        s.vs_user[4] = static_cast<uint32_t>(tes_sb), s.vs_user[5] = static_cast<uint32_t>(tes_sb >> 32);
        s.vs_user[6] = static_cast<uint32_t>(tes_img), s.vs_user[7] = static_cast<uint32_t>(tes_img >> 32);
        s.vs_user_count = 8;
        s.vs_vgprs = te->tes.num_vgprs < 8u ? 8u : te->tes.num_vgprs;
        s.ls_hs_config = te->tl.num_patches | (uint32_t{te->tl.in_cp} << 8) | (uint32_t{te->tl.out_cp} << 14);
        const auto dom = st.tes_ir->domain;
        const uint32_t t_type = dom == S::Domain::kIsolines ? 0u : dom == S::Domain::kTriangles ? 1u : 2u;
        const uint32_t t_part = st.tes_ir->spacing == S::Spacing::kFractionalOdd ? 2u
                                : st.tes_ir->spacing == S::Spacing::kFractionalEven ? 3u : 0u;
        const uint32_t t_topo = st.tes_ir->point_mode ? 0u : dom == S::Domain::kIsolines ? 1u : st.tes_ir->ccw ? 2u : 3u;
        s.tf_param = t_type | (t_part << 2) | (t_topo << 5);
    } else {
        if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) || !upload(d, vs->vs.code, vs->mc, vs->gen) ||
            ps->gen != d.code_gen) {
            // A reset during the second upload invalidated the first: retry once.
            if (!upload(d, ps->ps.fs.code, ps->mc, ps->gen) || !upload(d, vs->vs.code, vs->mc, vs->gen)) {
                self->pipe_reason = "shader too large";
                return false;
            }
        }
        s.vs = vs->mc, s.ps = ps->mc;
        if (!indices(f, st, draw, s, base) || !inputs(f, st, draw, base, in_table) ||
            !constants(f, st, 0, *st.vs_ir, vs_cb) || !constants(f, st, 1, *st.fs_ir, ps_cb) ||
            !storage_bufs(f, st, 0, *st.vs_ir, vs->imgs, vs_sb) || !storage_bufs(f, st, 1, *st.fs_ir, ps->imgs, ps_sb) ||
            !images(f, st, 0, *st.vs_ir, vs_img) || !images(f, st, 1, *st.fs_ir, img, ps->ps.fs.needs_mip_table)) {
            self->pipe_reason = "draw memory";
            return false;
        }
        if (st.so.nbuf) {
            const auto& b = st.so.buf[0];
            const uint64_t offset = st.so.append ? uint64_t{st.so.vertices[0]} * b.stride : 0;
            auto* desc = f.alloc(16, vs_sb);
            if (!desc) return false;
            raw_descriptor(d.isa, desc, vram_mc(d, b.mem.vram + offset), uint64_t{draw.count} * b.stride);
        }
        s.vs_user[0] = static_cast<uint32_t>(in_table), s.vs_user[1] = static_cast<uint32_t>(in_table >> 32);
        s.vs_user[2] = static_cast<uint32_t>(vs_cb), s.vs_user[3] = static_cast<uint32_t>(vs_cb >> 32);
        if (vs_img) {
            s.vs_user[4] = static_cast<uint32_t>(vs_sb), s.vs_user[5] = static_cast<uint32_t>(vs_sb >> 32);
            s.vs_user[6] = static_cast<uint32_t>(vs_img), s.vs_user[7] = static_cast<uint32_t>(vs_img >> 32);
            s.vs_user_count = 8;
        } else if (vs_sb) {
            s.vs_user[4] = static_cast<uint32_t>(vs_sb), s.vs_user[5] = static_cast<uint32_t>(vs_sb >> 32);
            s.vs_user_count = 6;
        } else {
            s.vs_user_count = 4;
        }
        const uint32_t min_vgprs = d.isa == Isa::kGfx11 && vs->vs.instance_id ? 9u : 8u;
        s.vs_vgprs = vs->vs.num_vgprs < min_vgprs ? min_vgprs : vs->vs.num_vgprs;
    }
    const auto rows = P::coord_rows(st.rs.flags, st.rs.coord_row, s.height);
    s.ps_user[0] = static_cast<uint32_t>(img), s.ps_user[1] = static_cast<uint32_t>(img >> 32);
    s.ps_user[2] = static_cast<uint32_t>(ps_cb), s.ps_user[3] = static_cast<uint32_t>(ps_cb >> 32);
    s.ps_user[4] = gpu::fmath::bits(rows.scale), s.ps_user[5] = gpu::fmath::bits(rows.offset);
    s.ps_user[6] = static_cast<uint32_t>(ps_sb), s.ps_user[7] = static_cast<uint32_t>(ps_sb >> 32);
    s.ps_user_count = kPixelUserSgprs;
    const auto& pso = ps->ps;
    s.ps_general = true;
    s.ps_vgprs = pso.fs.num_vgprs;
    s.ps_input_ena = pso.input_ena;
    s.sample_shading = pso.per_sample || st.ms.per_sample(pl.samples);
    s.col_format = pso.col_format;
    s.z_format = pso.z_format;
    s.db_shader = pso.db_control;
    s.vs_params = s.ps_params = static_cast<uint32_t>(pso.params.size());
    for (uint32_t p = 0; p < pso.params.size(); ++p) {
        const auto& in = st.fs_ir->inputs[pso.params[p]];
        if (in.sem == S::Sem::kPointCoord) {
            s.point_sprite = true;
            s.sprite_lower_left = st.rs.flags & abi::kPipeRsPointSpriteLowerLeft;
            s.ps_input_cntl[p] = (1u << 17) | 0x20u; // PT_SPRITE_TEX, default parameter
            continue;
        }
        bool linked = false;
        const auto& vout = pl.hw_gs ? st.gs_ir->outputs : pl.hw_tess ? st.tes_ir->outputs : st.vs_ir->outputs;
        for (const auto& o : vout) linked |= o.sem == in.sem && o.index == in.index;
        // Unwritten inputs read (0, 0, 0, 1) as in the software pipe.
        s.ps_input_cntl[p] = (linked ? p : 0x20u | (1u << 8)) | (uint32_t{pso.flat[p]} << 10);
    }
    // Colour targets
    s.ntargets = pl.ntargets ? pl.ntargets : 1;
    s.shader_mask = 0;
    bool logic = false;
    for (uint32_t i = 0; i < pl.ntargets; ++i) {
        const auto& c = st.color[i];
        if (!c.valid()) continue;
        const FormatInfo* fi;
        target_format(c.fmt, fi);
        auto& t = s.targets[i];
        const bool exported = pso.mrt_mask >> i & 1;
        if (pl.samples > 1) {
            MsLayout ml;
            ms_layout(c.fmt, pl.samples, c.tex_width, c.tex_height, c.depth, ml);
            t.mc = ml.align_mc(vram_mc(d, c.mem.vram));
            t.slice_start = t.slice_max = static_cast<uint16_t>(c.layer);
            t.pitch = 0, t.sw_mode = static_cast<uint8_t>(ml.sw_mode);
        } else {
            t.mc = vram_mc(d, c.mem.vram), t.pitch = c.pitch;
        }
        t.bytes = P::fmt_info(c.fmt).bytes;
        t.format = fi->cb, t.number = fi->number, t.swap = fi->swap;
        t.mask = exported ? st.blend[i].color_mask & 15 : 0;
        const char* why;
        if (!P::fmt_is_integer(c.fmt) && !st.blend[i].logic) blend_control(d.isa, st.blend[i], t.blend, why);
        logic |= st.blend[i].logic;
        if (exported) s.shader_mask |= 15u << (4 * i);
    }
    if (pl.ntargets && st.color[0].valid() && !P::fmt_is_integer(st.color[0].fmt) && !st.blend[0].logic &&
        st.blend[0].dual_source()) {
        s.dual_source = true;
        if (pso.mrt_mask & 2u) s.shader_mask |= 15u << 4;
        if (!(pso.mrt_mask & 3u)) s.targets[0].mask = 0; // no export at all hangs dual-source
    }
    if (logic) s.rop3 = rop3(st.blend[0].logic_op);
    for (uint32_t c = 0; c < 4; ++c) s.blend_color[c] = st.blend_color[c];
    const auto& vsh = pl.hw_gs ? ge->copy_vs : pl.hw_tess ? te->tes : vs->vs;
    s.clip_mask = static_cast<uint8_t>(vsh.clip_mask & st.rs.clip_mask);
    s.cull_mask = vsh.cull_mask;
    // Raster state
    s.native_vs = true;
    s.prim = draw.prim;
    s.vertices = draw.count;
    if (!s.restart) {
        if (draw.prim == abi::PipePrim::kLines) s.vertices -= s.vertices % 2u;
        else if (draw.prim == abi::PipePrim::kTriangles) s.vertices -= s.vertices % 3u;
        else if (draw.prim == abi::PipePrim::kQuads) s.vertices -= s.vertices % 4u;
        else if (draw.prim == abi::PipePrim::kQuadStrip) s.vertices -= s.vertices % 2u;
        else if (draw.prim == abi::PipePrim::kPatches && st.patch_vertices) s.vertices -= s.vertices % st.patch_vertices;
    }
    s.instances = draw.instances;
    s.instance_id = vsh.instance_id;
    s.cull = st.rs.cull;
    s.front_ccw = st.rs.flags & abi::kPipeRsFrontCcw;
    s.half_z = st.rs.flags & abi::kPipeRsClipHalfZ;
    s.flat_first = st.rs.flags & abi::kPipeRsFlatFirst;
    s.depth_clamp = st.rs.flags & abi::kPipeRsDepthClamp;
    s.raster_discard = (st.rs.flags & abi::kPipeRsDiscard) != 0;
    s.count_samples = st.count_samples;
    s.poly_front = st.rs.poly_front, s.poly_back = st.rs.poly_back;
    auto face_off = [&](abi::PipePolyMode m) {
        const uint32_t f = m == abi::PipePolyMode::kFill ? abi::kPipeRsOffsetFill
                           : m == abi::PipePolyMode::kLine ? abi::kPipeRsOffsetLine : abi::kPipeRsOffsetPoint;
        return (st.rs.flags & f) != 0u;
    };
    s.offset_front = face_off(st.rs.poly_front);
    s.offset_back = face_off(st.rs.poly_back);
    if (s.offset_front || s.offset_back) {
        const bool zfloat = st.zs.valid() && st.zs.fmt == F::kZ32Float;
        s.offset_float = zfloat;
        s.offset_db_bits = zfloat ? 23u : (st.zs.valid() && st.zs.fmt == F::kZ16Unorm) ? 16u : 24u;
        s.offset_factor = st.rs.offset_factor;
        s.offset_units = st.rs.offset_units * (zfloat ? 1.0f : 2.0f);
        s.offset_clamp = st.rs.offset_clamp;
    }
    s.point_size = st.rs.point_size;
    s.vertex_point_size = vsh.point_size;
    s.line_width = st.rs.line_width;
    s.vp_x = st.vp.x, s.vp_y = st.vp.y, s.vp_w = st.vp.w, s.vp_h = st.vp.h;
    s.vp_near = st.vp.znear, s.vp_far = st.vp.zfar;
    s.x0 = 0, s.y0 = 0, s.x1 = s.width, s.y1 = s.height;
    if (st.scissor_en) {
        const auto& r = st.scissor;
        if (r.x >= s.width || r.y >= s.height || !r.w || !r.h) {
            ++d.hw_noop;
            return true;
        }
        s.x0 = r.x, s.y0 = r.y;
        if (r.w < s.width - r.x) s.x1 = r.x + r.w;
        if (r.h < s.height - r.y) s.y1 = r.y + r.h;
    }
    uint32_t cmd[kDrawMaxDw];
    s.border_mc = f.border_mc;
    const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
    if (!n) {
        self->pipe_reason = "draw state";
        return false;
    }
    // Keep storage writes, queries and feedback reads behind their own fence.
    const auto& color = st.color[0];
    const DrawBatch batch{s.targets[0].mc, s.depth, color.pitch, s.width, s.height, static_cast<uint32_t>(color.fmt),
                          draw.prim == abi::PipePrim::kPoints, s.ps};
    bool compatible = !st.so.nbuf && d.isa == Isa::kGfx103 && pl.samples == 1 && !pl.hw_tess && !pl.hw_gs && pl.ntargets == 1 && color.valid() && !st.count_samples;
    auto aliases = [&](const P::Mem& mem) {
        return mem.size && mem.vram < color.mem.vram + color.mem.size && color.mem.vram < mem.vram + mem.size;
    };
    for (uint32_t stage = 0; compatible && stage < 2; ++stage) {
        const auto& ir = *(stage ? st.fs_ir : st.vs_ir);
        if (!ir.images.empty() || !ir.sbufs.empty()) compatible = false;
        for (const auto& smp : ir.samplers)
            if (aliases(st.tex[stage][smp.unit].tex.mem)) compatible = false;
        for (const auto& u : ir.cbufs)
            if (aliases(st.cb[stage][u.binding].mem)) compatible = false;
    }
    for (uint32_t a = 0; compatible && a < st.nattrib; ++a)
        if (aliases(st.vb[st.attrib[a].slot].mem)) compatible = false;
    if (draw.indexed && aliases(st.ib.mem)) compatible = false;
    if (!gfx_ring_submit_async(d, d.gfx, cmd, n, true, compatible ? &batch : nullptr)) {
        d.graphics_info = "draw_failed";
        return false;
    }
    if (pl.hw_tess) {
        d.tess_rings_dirty = false;
        ++d.hw_tess_draws;
    }
    if (pl.hw_gs) {
        d.gs_rings_dirty = false;
        ++d.hw_gs_draws;
    }
    if (pl.depth && pl.samples == 1) {
        if (s.depth_write) d.z_dirty = true;
        if (s.stencil_en && (st.ds.front.writemask || st.ds.back.writemask)) d.s_dirty = true;
    }
    if (compatible) track_draw(d.gfx, st, draw);
    if (d.isa == Isa::kGfx103) {
        ++d.shader_draws;
        d.vs_dw += vsh.code.size();
        d.ps_dw += pso.fs.code.size();
        d.vs_regs += s.vs_vgprs;
        d.ps_regs += s.ps_vgprs;
    }
    {
        uint64_t np = 0;
        switch (draw.prim) {
        case abi::PipePrim::kPoints:        np = draw.count; break;
        case abi::PipePrim::kLines:         np = draw.count / 2u; break;
        case abi::PipePrim::kLineStrip:     np = draw.count > 1u ? draw.count - 1u : 0u; break;
        case abi::PipePrim::kLineLoop:      np = draw.count > 1u ? draw.count : 0u; break;
        case abi::PipePrim::kTriangles:     np = draw.count / 3u; break;
        case abi::PipePrim::kTriangleStrip:
        case abi::PipePrim::kTriangleFan:
        case abi::PipePrim::kPolygon:       np = draw.count > 2u ? draw.count - 2u : 0u; break;
        case abi::PipePrim::kQuads:         np = (draw.count / 4u) * 2u; break;
        case abi::PipePrim::kQuadStrip:     np = draw.count >= 4u ? ((draw.count - 2u) / 2u) * 2u : 0u; break;
        default: break;
        }
        if (st.so.nbuf) {
            if (!gfx_ring_wait_idle(d, d.gfx)) return false;
            st.so.vertices[0] = (st.so.append ? st.so.vertices[0] : 0) + draw.count;
            d.prims_written[0] += np;
        }
        d.prims_generated[0] += np * draw.instances;
    }
    ++d.hw_draws;
    return true;
}

// The clear shader consumes window-space vertices. The scissor and the
// rectangle both use the clipped bounds so a partial depth clear touches
// only the selected pixels of the resident tiles.
bool clear_quad(Device& d, DrawState& s, uint32_t samples, uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh,
                float zv, const float rgba[4]) {
    Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
    uint64_t v_mc = 0;
    uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
    if (!vp || !vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
    const float fx0 = static_cast<float>(x0), fy0 = static_cast<float>(y0);
    const float fx1 = static_cast<float>(x0 + rw), fy1 = static_cast<float>(y0 + rh);
    const float verts[6][8] = {
        {fx0, fy0, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
        {fx1, fy0, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
        {fx1, fy1, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
        {fx0, fy0, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
        {fx1, fy1, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
        {fx0, fy1, zv, 1, rgba[0], rgba[1], rgba[2], rgba[3]},
    };
    __builtin_memcpy(vp, verts, sizeof verts);
    s.isa = d.isa, s.attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0;
    s.vs = d.solid_vs_mc, s.ps = d.solid_ps_mc;
    s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
    s.vs_user_count = 4, s.vs_vgprs = 16;
    s.x0 = x0, s.y0 = y0, s.x1 = x0 + rw, s.y1 = y0 + rh;
    s.samples = static_cast<uint8_t>(samples);
    s.msaa_en = samples > 1, s.sample_mask = ~0u;
    uint32_t cmd[kDrawMaxDw];
    const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
    // A depth-only draw uses only the private arena. Give it a batch
    // distinct from every colour draw so it stays ordered without making
    // subsequent uploads to unrelated BOs take the ring write path.
    const DrawBatch batch{0, s.depth, 0, s.width, s.height, 0};
    const bool private_z = d.isa == Isa::kGfx103 && samples == 1 && s.depth && !s.shader_mask;
    return n && gfx_ring_submit_async(d, d.gfx, cmd, n, true, private_z ? &batch : nullptr);
}

void clear_stencil_state(DrawState& s, uint8_t ref, uint8_t mask) {
    s.stencil_en = true;
    s.st_front = {abi::PipeCompare::kAlways, abi::PipeStencilOp::kKeep, abi::PipeStencilOp::kKeep,
                  abi::PipeStencilOp::kReplace, ref, 0xff, mask};
    s.st_back = s.st_front;
}

bool ms_clear(Device& d, FbDev* self, P::State& st, const P::Clear& op, uint32_t samples) {
    const bool all = op.mask & abi::kPipeClearNoMasks;
    if (!d.gfx.ready || d.solid.vs.empty() || d.solid.ps.empty()) {
        self->pipe_reason = "multisampled clear";
        return false;
    }
    auto rect = [&](uint32_t w, uint32_t h, uint32_t& x0, uint32_t& y0, uint32_t& rw, uint32_t& rh) {
        x0 = 0, y0 = 0, rw = w, rh = h;
        if (!st.scissor_en) return;
        const auto& r = st.scissor;
        if (r.x >= w || r.y >= h || !r.w || !r.h) { rw = rh = 0; return; }
        x0 = r.x, y0 = r.y;
        rw = r.w < w - r.x ? r.w : w - r.x;
        rh = r.h < h - r.y ? r.h : h - r.y;
    };
    if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
        !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen) || d.solid_vs_gen != d.code_gen) {
        if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
            !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen)) return false;
    }
    if (op.mask & abi::kPipeClearColor) {
        for (uint32_t i = 0; i < st.ncolor && i < P::kMaxTargets; ++i) {
            const auto& c = st.color[i];
            if (!c.valid()) continue;
            const uint8_t mask = all ? 15u : (st.blend[i].color_mask & 15u);
            if (!mask) continue;
            uint32_t x0, y0, rw, rh;
            rect(c.width, c.height, x0, y0, rw, rh);
            if (!rw || !rh) continue;
            const FormatInfo* fi = nullptr;
            MsLayout ml;
            if (!target_format(c.fmt, fi) || !ms_surf_ok(d, c, samples, ml) || ml.depth) return false;
            DrawState s{.pc_lines = d.pc_lines};
            s.width = c.width, s.height = c.height, s.ntargets = 1, s.shader_mask = 15;
            s.targets[0] = {ml.align_mc(vram_mc(d, c.mem.vram)), 0, 0,
                            fi->cb, fi->number, fi->swap, P::fmt_info(c.fmt).bytes, mask, static_cast<uint8_t>(ml.sw_mode),
                            static_cast<uint16_t>(c.layer), static_cast<uint16_t>(c.layer)};
            float rgba[4];
            if (P::fmt_is_integer(c.fmt)) {
                for (uint32_t k = 0; k < 4; ++k) rgba[k] = __builtin_bit_cast(float, op.color_bits[k]);
            } else {
                for (uint32_t k = 0; k < 4; ++k) rgba[k] = op.color[k];
            }
            if (!clear_quad(d, s, samples, x0, y0, rw, rh, 0.0f, rgba)) return false;
        }
    }
    const auto& z = st.zs;
    const bool depth = (op.mask & abi::kPipeClearDepth) && (all || st.ds.depth_write) && z.valid();
    const uint32_t stencil = op.mask & abi::kPipeClearStencil && z.valid() ? (all ? 255u : st.ds.front.writemask) : 0;
    if (depth || stencil) {
        uint32_t x0, y0, rw, rh;
        rect(z.width, z.height, x0, y0, rw, rh);
        if (rw && rh) {
            if (d.isa == Isa::kGfx103 && z.pitch && !z.tiling && !z.driver_zs && z.layers == 1 &&
                z.samples == samples && z.fmt == F::kZ24UnormS8Uint && !st.stencil.valid() &&
                z.sample_stride == uint64_t{z.pitch} * z.height && z.sample_stride <= z.mem.size / samples &&
                uint64_t{z.width} * 4 <= z.pitch && in_vram(d, z.mem)) {
                // Linear planes need no tile conversion. Preserve masked bits within the clipped rows.
                const uint32_t mask = (depth ? 0xffffffu : 0u) | (stencil << 24);
                const uint32_t bits = gpu::sw::unorm24(op.depth) | (uint32_t{op.stencil} << 24);
                const uint64_t start = uint64_t{y0} * z.pitch + uint64_t{x0} * 4;
                if (!depth_resolve(d)) return false;
                for (uint32_t i = 0; i < samples; ++i) {
                    auto plane = host_surface(d, P::sample_plane(z, i));
                    plane.mem.vram += start, plane.mem.size -= start;
                    plane.width = rw, plane.height = rh;
                    if (!depth_fill(d, plane, bits, mask)) return false;
                }
                d.invalidate();
                ++d.hw_clears;
                return true;
            }
            DrawState s{.pc_lines = d.pc_lines};
            s.width = z.width, s.height = z.height, s.ntargets = 1, s.shader_mask = 0;
            s.samples = static_cast<uint8_t>(samples);
            if (z.layers != 1 || !bind_ms_zs(d, st, s, 0, stencil != 0)) return false;
            s.depth_test = s.depth_write = depth && s.depth;
            s.depth_func = abi::PipeCompare::kAlways;
            if (stencil && s.stencil) clear_stencil_state(s, op.stencil, stencil);
            const float rgba[4]{};
            if (!clear_quad(d, s, samples, x0, y0, rw, rh, gpu::fmath::clamp(op.depth, 0.f, 1.f), rgba)) return false;
        }
    }
    d.invalidate();
    ++d.hw_clears;
    return true;
}

bool clear(FbDev* self, P::State& st, const P::Clear& op) {
    auto& d = *reinterpret_cast<Device*>(self);
    const bool all = op.mask & abi::kPipeClearNoMasks;
    const uint32_t samples = P::target_samples(st);
    if (samples > 1) return ms_clear(d, self, st, op, samples);
    if (!d.queue.ready || !self->hw_fill_area) return false;
    auto rect = [&](uint32_t w, uint32_t h, uint32_t& x0, uint32_t& y0, uint32_t& rw, uint32_t& rh) {
        x0 = 0, y0 = 0, rw = w, rh = h;
        if (!st.scissor_en) return;
        const auto& r = st.scissor;
        if (r.x >= w || r.y >= h || !r.w || !r.h) { rw = rh = 0; return; }
        x0 = r.x, y0 = r.y;
        rw = r.w < w - r.x ? r.w : w - r.x;
        rh = r.h < h - r.y ? r.h : h - r.y;
    };
    const auto& z = st.zs;
    const bool depth = (op.mask & abi::kPipeClearDepth) && (all || st.ds.depth_write) && z.valid();
    const uint32_t stencil = op.mask & abi::kPipeClearStencil && z.valid() ? (all ? 255u : st.ds.front.writemask) : 0;
    const bool separate = stencil && st.stencil.valid();
    if (separate && (st.stencil.tiling || st.stencil.driver_zs || !st.stencil.pitch ||
                     st.stencil.layers != 1 || !in_vram(d, st.stencil.mem))) return false;
    const bool zscissored = st.scissor_en && (st.scissor.x || st.scissor.y || st.scissor.w < z.width || st.scissor.h < z.height);
    // Partial packed clears must preserve both aspects outside the rectangle.
    // Reuse the same tiled stencil import and writeback as stencil draws.
    const bool tiled_stencil = separate || (stencil && d.isa == Isa::kGfx103 &&
        ((zscissored && z.fmt == F::kZ24UnormS8Uint) || z.fmt == F::kZ32FloatS8X24Uint));
    const bool zok = z.fmt == F::kZ16Unorm || z.fmt == F::kZ24UnormS8Uint || z.fmt == F::kZ32Float ||
                     (z.fmt == F::kZ32FloatS8X24Uint && (!stencil || tiled_stencil));
    uint32_t zx, zy, zw, zh;
    rect(z.width, z.height, zx, zy, zw, zh);
    const bool partial_z = zscissored && depth && zw && zh;
    if ((depth || stencil) && zw && zh && ((zscissored && ((stencil && !tiled_stencil) || d.isa != Isa::kGfx103)) || !zok ||
                               z.tiling || z.driver_zs || !z.pitch || z.layers != 1 || !in_vram(d, z.mem) ||
                               (z.fmt == F::kZ16Unorm && (z.width & 1u)))) {
        self->pipe_reason = zscissored ? "scissored clear" : "depth clear";
        return false;
    }
    uint8_t pixel[16];
    bool quad_color[P::kMaxTargets]{};
    DepthLayout layout;
    if ((partial_z || tiled_stencil) &&
        (!d.gfx.ready || d.solid.vs.empty() || d.solid.ps.empty() ||
         !layout.init(d.isa, d.read(d.regs.gb_addr_config), z.width, z.height) ||
         layout.bytes + (tiled_stencil ? stencil_bytes_1x(z.width, z.height) : 0u) > d.render_bytes / 2)) {
        self->pipe_reason = partial_z ? "scissored depth layout" : "stencil depth layout";
        return false;
    }
    // A second frame can clear the same resident depth tiles behind the
    // first frame's draws. The compute fill would first drain the graphics
    // queue. Keep it for a new attachment, where it also reserves the tiles
    // before any new draw descriptors can be allocated over them.
    const bool resident_z = !zscissored && depth && !stencil && d.isa == Isa::kGfx103 && d.gfx.ready &&
                            !d.solid.vs.empty() && !d.solid.ps.empty() && depth_resident(d, host_surface(d, z)) &&
                            depth_reserve(d) <= d.render_bytes / 2;
    bool need_quad = partial_z || resident_z || tiled_stencil;
    if (op.mask & abi::kPipeClearColor) {
        for (uint32_t i = 0; i < st.ncolor && i < P::kMaxTargets; ++i) {
            const auto& c = st.color[i];
            if (!c.valid()) continue;
            uint32_t x0, y0, rw, rh;
            rect(c.width, c.height, x0, y0, rw, rh);
            if (!rw || !rh) continue;
            const uint32_t bytes = P::fmt_info(c.fmt).bytes;
            const uint8_t mask = all ? 15u : (st.blend[i].color_mask & 15u);
            if (!mask) continue;
            const bool fill_ok = (bytes == 1 || bytes == 2 || bytes == 4) && !((uint64_t{x0} * bytes) & 3u) &&
                                 !((uint64_t{rw} * bytes) & 3u) && mask == 15 &&
                                 !c.tiling && !c.driver_zs && c.layers == 1 && c.pitch && in_vram(d, c.mem) &&
                                 gpu::sw::sw_pack_clear(c.fmt, op, pixel);
            if (fill_ok) continue;
            const FormatInfo* fi = nullptr;
            if (d.gfx.ready && !d.solid.vs.empty() && !d.solid.ps.empty() && target_format(c.fmt, fi) &&
                !c.tiling && !c.driver_zs && c.layers == 1 && c.pitch && !(c.pitch & 255) &&
                in_vram(d, c.mem) && !(vram_mc(d, c.mem.vram) & 255) &&
                c.width <= 16384 && c.height <= 16384 &&
                uint64_t{c.pitch} * (c.height - 1) + uint64_t{c.width} * bytes <= c.mem.size) {
                quad_color[i] = need_quad = true;
                continue;
            }
            self->pipe_reason = "colour clear";
            return false;
        }
    }
    if (need_quad && (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
                      !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen) || d.solid_vs_gen != d.code_gen)) {
        if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) ||
            !upload(d, d.solid.ps, d.solid_ps_mc, d.solid_ps_gen)) return false;
    }
    if (op.mask & abi::kPipeClearColor) {
        for (uint32_t i = 0; i < st.ncolor && i < P::kMaxTargets; ++i) {
            const auto& c = st.color[i];
            if (!c.valid()) continue;
            uint32_t x0, y0, rw, rh;
            rect(c.width, c.height, x0, y0, rw, rh);
            if (!rw || !rh) continue;
            const uint8_t mask = all ? 15u : (st.blend[i].color_mask & 15u);
            if (!mask) continue;
            overlap_resolve(d, c.mem.vram, c.mem.size);
            if (quad_color[i]) {
                const FormatInfo* fi = nullptr;
                target_format(c.fmt, fi);
                DrawState s{.pc_lines = d.pc_lines};
                float rgba[4];
                if (P::fmt_is_integer(c.fmt)) {
                    for (uint32_t k = 0; k < 4; ++k) rgba[k] = __builtin_bit_cast(float, op.color_bits[k]);
                } else {
                    for (uint32_t k = 0; k < 4; ++k) rgba[k] = op.color[k];
                }
                s.width = c.width, s.height = c.height, s.ntargets = 1, s.shader_mask = 15;
                s.targets[0] = {vram_mc(d, c.mem.vram), c.pitch, 0, fi->cb, fi->number, fi->swap,
                                P::fmt_info(c.fmt).bytes, mask, 0};
                if (!clear_quad(d, s, 1, x0, y0, rw, rh, 0.0f, rgba)) return false;
                continue;
            }
            const uint32_t bytes = P::fmt_info(c.fmt).bytes;
            gpu::sw::sw_pack_clear(c.fmt, op, pixel);
            const uint32_t value = bytes == 1 ? pixel[0] : bytes == 2 ? abi::rd_le16(pixel) : abi::rd_le32(pixel);
            if (!self->hw_fill_area(self, Area{c.mem.vram, c.pitch, x0, y0}, rw, rh, bytes, value)) return false;
        }
    }
    if ((depth || stencil) && zw && zh) {
        const P::Surface zs = host_surface(d, z);
        const float v = gpu::fmath::clamp(op.depth, 0.f, 1.f);
        if (tiled_stencil || partial_z || (resident_z && depth_resident(d, zs))) {
            DrawState s{.pc_lines = d.pc_lines};
            if (tiled_stencil) {
                if (!acquire_linear_zs(d, st, 0, true, !zscissored && stencil == 0xff)) return false;
                s.stencil = d.mc + d.s_offset;
                clear_stencil_state(s, op.stencil, stencil);
            } else if (partial_z && !depth_acquire(d, zs, layout)) return false;
            s.depth = d.mc + d.render;
            float native = v;
            if (z.fmt == F::kZ16Unorm) native = float(static_cast<uint32_t>(v * 65535.0f + 0.5f)) / 65535.0f;
            if (z.fmt == F::kZ24UnormS8Uint) native = float(gpu::sw::unorm24(v)) / 16777215.f;
            s.width = z.width, s.height = z.height, s.ntargets = 1, s.shader_mask = 0;
            s.depth_test = s.depth_write = depth;
            s.depth_func = abi::PipeCompare::kAlways;
            const float rgba[4]{};
            if (!clear_quad(d, s, 1, zx, zy, zw, zh, native, rgba)) return false;
            if (resident_z) ++d.z_queued;
            if (depth) d.z_dirty = true;
            if (tiled_stencil) d.s_dirty = true;
        } else if (z.fmt == F::kZ16Unorm) {
            const uint32_t q16 = static_cast<uint32_t>(v * 65535.0f + 0.5f);
            const float native = float(q16) / 65535.0f;
            if (depth && !depth_clear_tiles(d, zs, gpu::fmath::bits(native))) {
                if (!depth_resolve(d) || !self->hw_fill_area(self, Area{z.mem.vram, z.pitch, 0, 0}, z.width, z.height, 2, q16))
                    return false;
            }
        } else {
            const bool packed = z.fmt == F::kZ24UnormS8Uint;
            const uint32_t mask = packed ? (depth ? 0xffffffu : 0) | (stencil << 24) : (depth ? ~0u : 0);
            const uint32_t bits = packed ? gpu::sw::unorm24(v) | (uint32_t{op.stencil} << 24) : gpu::fmath::bits(v);
            const float native = packed ? float(bits & 0xffffffu) / 16777215.f : v;
            if (mask && !(depth && !stencil && depth_clear_tiles(d, zs, gpu::fmath::bits(native)))) {
                if (!depth_resolve(d) || !depth_fill(d, zs, bits, mask)) return false;
            }
        }
    }
    ++d.hw_clears;
    return true;
}

bool pipe_blit(FbDev* self, const P::Surface& dst, const P::Rect& dr, const P::Surface& src, const P::Rect& sr,
               abi::PipeFilter filter, bool mirror_x, bool mirror_y) {
    auto& d = *reinterpret_cast<Device*>(self);
    if (!dr.w || !dr.h || !sr.w || !sr.h) return true;
    if (dst.samples != 1 || src.samples != 1 || dst.tiling || src.tiling || dst.driver_zs || src.driver_zs ||
        !dst.pitch || !src.pitch || dst.layers != 1 || src.layers != 1 ||
        !in_vram(d, dst.mem) || !in_vram(d, src.mem)) {
        self->pipe_reason = "blit layout";
        return false;
    }
    const uint64_t s0 = src.mem.vram, s1 = s0 + src.mem.size, d0 = dst.mem.vram, d1 = d0 + dst.mem.size;
    if (s0 < d1 && d0 < s1) {
        self->pipe_reason = "overlapping blit";
        return false;
    }
    overlap_resolve(d, src.mem.vram, src.mem.size);
    overlap_resolve(d, dst.mem.vram, dst.mem.size);
    const P::FmtInfo& df = P::fmt_info(dst.fmt);
    // Fast path: unscaled, unmirrored, same-format 1/2/4/8/16-byte bitwise copy via MEC compute.
    if (dst.fmt == src.fmt && dr.w == sr.w && dr.h == sr.h && !mirror_x && !mirror_y && self->hw_copy_area &&
        (df.bytes == 1 || df.bytes == 2 || df.bytes == 4 || df.bytes == 8 || df.bytes == 16) &&
        !((uint64_t{dr.x} * df.bytes) & 3u) && !((uint64_t{sr.x} * df.bytes) & 3u) &&
        !((uint64_t{dr.w} * df.bytes) & 3u)) {
        const uint32_t mul = df.bytes > 4 ? df.bytes / 4u : 1u;
        const uint32_t bpp = df.bytes > 4 ? 4u : df.bytes;
        if (self->hw_copy_area(self, Area{dst.mem.vram, dst.pitch, dr.x * mul, dr.y},
                               Area{src.mem.vram, src.pitch, sr.x * mul, sr.y}, dr.w * mul, dr.h, bpp)) {
            ++d.hw_blits;
            return true;
        }
    }
    // General 3D textured-quad blit for scaling, mirroring, filtering, and color format conversion.
    const FormatInfo* dfi = nullptr;
    if (!d.gfx.ready || d.texture.vs.empty() || d.texture.ps.empty() ||
        !target_format(dst.fmt, dfi) || P::fmt_is_integer(dst.fmt) || P::fmt_is_integer(src.fmt) ||
        df.kind == P::kDepth || P::fmt_info(src.fmt).kind == P::kDepth ||
        (dst.pitch & 255) || (vram_mc(d, dst.mem.vram) & 255) ||
        dst.width > 16384 || dst.height > 16384 ||
        uint64_t{dst.pitch} * (dst.height - 1) + uint64_t{dst.width} * df.bytes > dst.mem.size) {
        self->pipe_reason = "blit format";
        return false;
    }
    P::TexBinding tb{};
    tb.tex.mem = src.mem, tb.tex.fmt = src.fmt, tb.tex.target = abi::PipeTexTarget::k2D;
    tb.tex.width = src.width, tb.tex.height = src.height, tb.tex.depth = 1, tb.tex.levels = 1, tb.tex.samples = 1;
    tb.tex.pitch = src.pitch;
    for (uint8_t c = 0; c < 4; ++c) tb.tex.swizzle[c] = c;
    tb.samp.wrap[0] = tb.samp.wrap[1] = tb.samp.wrap[2] = abi::PipeWrap::kClampToEdge;
    tb.samp.min = tb.samp.mag = filter, tb.samp.mip = abi::PipeMipFilter::kNone;
    ImageView iv;
    uint32_t samp[4];
    const char* why = nullptr;
    if (!image_descriptor(d.isa, tb.tex, vram_mc(d, src.mem.vram), iv, why) ||
        !sampler_descriptor(d.isa, tb, samp, why)) {
        self->pipe_reason = why ? why : "blit source";
        return false;
    }
    if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
        !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen) || d.blit_vs_gen != d.code_gen) {
        if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
            !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen)) {
            self->pipe_reason = "blit shader";
            return false;
        }
    }
    Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
    uint64_t v_mc = 0;
    uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
    if (!vp) {
        self->pipe_reason = "blit memory";
        return false;
    }
    const float x0 = static_cast<float>(dr.x), y0 = static_cast<float>(dr.y);
    const float x1 = static_cast<float>(dr.x + dr.w), y1 = static_cast<float>(dr.y + dr.h);
    const float iw = 1.0f / static_cast<float>(src.width), ih = 1.0f / static_cast<float>(src.height);
    float u0 = static_cast<float>(sr.x) * iw, u1 = static_cast<float>(sr.x + sr.w) * iw;
    float v0 = static_cast<float>(sr.y) * ih, v1 = static_cast<float>(sr.y + sr.h) * ih;
    if (mirror_x) { const float t = u0; u0 = u1; u1 = t; }
    if (mirror_y) { const float t = v0; v0 = v1; v1 = t; }
    const float verts[6][8] = {
        {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y0, 0, 1, u1, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0},
        {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0}, {x0, y1, 0, 1, u0, v1, 0, 0},
    };
    __builtin_memcpy(vp, verts, sizeof verts);
    DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
    s.width = dst.width, s.height = dst.height;
    s.x0 = dr.x, s.y0 = dr.y, s.x1 = dr.x + dr.w, s.y1 = dr.y + dr.h;
    s.vs = d.blit_vs_mc, s.ps = d.blit_ps_mc;
    s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
    if (!vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
    s.vs_user_count = 4, s.vs_vgprs = 16;
    for (uint32_t i = 0; i < 8; ++i) s.ps_user[i] = iv.words[i];
    for (uint32_t i = 0; i < 4; ++i) s.ps_user[8 + i] = samp[i];
    s.ps_user_count = 12;
    s.ntargets = 1, s.shader_mask = 15;
    s.targets[0] = {vram_mc(d, dst.mem.vram), dst.pitch, 0, dfi->cb, dfi->number, dfi->swap, df.bytes, 15};
    uint32_t cmd[kDrawMaxDw];
    const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
    if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) {
        self->pipe_reason = "blit failed";
        return false;
    }
    ++d.hw_blits;
    return true;
}

// Lazily compiled pixel shaders for MSAA resolve and sample fetch:
// 0=resolve2, 1=resolve4, 2=resolve8, 3=fetch_color, 4=fetch_depth, 5=fetch_stencil
struct MsResolveCache {
    Isa isa = Isa::kGfx103;
    bool built[6]{};
    PixelShader ps[6]{};
    uint64_t mc[6]{};
    uint32_t gen[6]{};
};
MsResolveCache g_ms_cache{};

const PixelShader* ms_resolve_ps(Device& d, uint32_t kind, uint64_t& mc_out) {
    if (g_ms_cache.isa != d.isa) g_ms_cache = {.isa = d.isa};
    if (!g_ms_cache.built[kind]) {
        S::Module ir;
        ir.stage = S::Stage::kFragment;
        ir.cbuf(0, 1);
        ir.sampler(0, S::TexTarget::k2DMSArray);
        const auto in = ir.input(S::Sem::kGeneric, 0, S::Interp::kNoPerspective);
        const auto coord = ir.temp();
        ir.emit(S::Op::kFloor, S::rdst(coord, 3), S::isrc(in));
        ir.emit(S::Op::kF2I, S::rdst(coord, 3), S::rsrc(coord));
        ir.emit(S::Op::kMov, S::rdst(coord, 4), S::csrc(0, 0, S::swz_rep(1)));
        if (kind == 4) {
            const auto out = ir.output(S::Sem::kDepth, 0);
            const auto v = ir.temp();
            auto& tx = ir.emit(S::Op::kTxf, S::rdst(v, 1), S::rsrc(coord), S::csrc(0, 0));
            tx.unit = 0, tx.target = S::TexTarget::k2DMSArray;
            ir.emit(S::Op::kMov, S::odst(out, 1), S::rsrc(v));
        } else if (kind == 3 || kind == 5) {
            const auto out = ir.output(S::Sem::kColor, 0);
            const auto v = ir.temp();
            auto& tx = ir.emit(S::Op::kTxf, S::rdst(v, 15), S::rsrc(coord), S::csrc(0, 0));
            tx.unit = 0, tx.target = S::TexTarget::k2DMSArray;
            ir.emit(S::Op::kMov, S::odst(out, 15), S::rsrc(v));
        } else {
            const uint32_t ns = 2u << kind;
            const auto out = ir.output(S::Sem::kColor, 0);
            const auto acc = ir.temp(), tmp = ir.temp();
            for (uint32_t s = 0; s < ns; ++s) {
                auto& tx = ir.emit(S::Op::kTxf, S::rdst(s == 0 ? acc : tmp, 15), S::rsrc(coord),
                                   S::msrc(ir.imm_u(s, 0, 0, 0)));
                tx.unit = 0, tx.target = S::TexTarget::k2DMSArray;
                if (s > 0) ir.emit(S::Op::kAdd, S::rdst(acc, 15), S::rsrc(acc), S::rsrc(tmp));
            }
            const float inv = 1.0f / static_cast<float>(ns);
            ir.emit(S::Op::kMul, S::odst(out, 15), S::rsrc(acc), S::msrc(ir.imm_f(inv, inv, inv, inv)));
        }
        if (ir.failed() || !compile_pixel(d.isa, ir, PixelKey{.stencil_copy = kind == 5}, g_ms_cache.ps[kind])) return nullptr;
        g_ms_cache.built[kind] = true;
    }
    if (!upload(d, g_ms_cache.ps[kind].fs.code, g_ms_cache.mc[kind], g_ms_cache.gen[kind])) return nullptr;
    mc_out = g_ms_cache.mc[kind];
    return &g_ms_cache.ps[kind];
}

bool pipe_blit_region(FbDev* self, const P::Surface& ds, const P::Surface& ss, const P::Blit& b) {
    auto& d = *reinterpret_cast<Device*>(self);
    if (!d.gfx.ready || d.solid.vs.empty() || d.texture.vs.empty() || d.texture.ps.empty()) return false;
    const P::BlitSpan xs = P::blit_span(b, 0, ds.width, ss.width);
    const P::BlitSpan ys = P::blit_span(b, 1, ds.height, ss.height);
    if (xs.empty() || ys.empty()) return true;
    const bool is_depth = (b.mask & (abi::kPipeBlitDepth | abi::kPipeBlitStencil)) != 0;
    const auto packed = [](F f) { return f == F::kZ24UnormS8Uint || f == F::kZ32FloatS8X24Uint; };
    const bool expand = !is_depth && ds.samples == 1 && ss.samples == 1 && P::fmt_is_integer(ds.fmt) && ds.fmt != ss.fmt;
    if (ds.pitch && ss.pitch && (expand || (is_depth && packed(ds.fmt) && packed(ss.fmt)))) {
        auto planes = [&](const P::Surface& s) {
            return s.layers == 1 && !s.driver_zs && !s.tiling && s.samples && s.samples <= 8 &&
                   d.resident(host_address(d, s.mem.vram), s.mem.size) &&
                   (s.samples == 1 || (s.sample_stride == uint64_t{s.pitch} * s.height &&
                                      s.sample_stride <= s.mem.size / s.samples));
        };
        if (!planes(ds) || !planes(ss) || (ds.samples > 1 && ss.samples > 1 && ds.samples != ss.samples) ||
            (ds.mem.vram < ss.mem.vram + ss.mem.size && ss.mem.vram < ds.mem.vram + ds.mem.size)) return false;
        // Resolve depth/stencil from sample zero, or copy one plane per destination sample.
        for (uint32_t i = 0; i < ds.samples; ++i)
            if (!packed_blit(d, host_surface(d, P::sample_plane(ds, i)),
                             host_surface(d, P::sample_plane(ss, i)), b, xs, ys)) return false;
        ++d.hw_blits;
        return true;
    }
    if (ds.samples == 1 && ss.samples == 1) {
        if (is_depth) return false;
        // Let unscaled, unmirrored, same-format copies go through pipe_blit's bitwise-exact MEC path.
        const bool same_unscaled = ds.fmt == ss.fmt &&
            (b.dst[2] - b.dst[0]) == (b.src[2] - b.src[0]) && (b.dst[3] - b.dst[1]) == (b.src[3] - b.src[1]) &&
            b.dst[2] > b.dst[0] && b.dst[3] > b.dst[1];
        if (same_unscaled) return false;
        const P::FmtInfo& df = P::fmt_info(ds.fmt);
        const FormatInfo* dfi = nullptr;
        if (ds.tiling || ss.tiling || ds.driver_zs || ss.driver_zs || !ds.pitch || !ss.pitch ||
            ds.layers != 1 || ss.layers != 1 || !in_vram(d, ds.mem) || !in_vram(d, ss.mem) ||
            !target_format(ds.fmt, dfi) || P::fmt_is_integer(ds.fmt) || P::fmt_is_integer(ss.fmt) ||
            df.kind == P::kDepth || P::fmt_info(ss.fmt).kind == P::kDepth ||
            (ds.pitch & 255) || (vram_mc(d, ds.mem.vram) & 255) || ds.width > 16384 || ds.height > 16384 ||
            uint64_t{ds.pitch} * (ds.height - 1) + uint64_t{ds.width} * df.bytes > ds.mem.size)
            return false;
        const uint64_t s0 = ss.mem.vram, s1 = s0 + ss.mem.size, d0 = ds.mem.vram, d1 = d0 + ds.mem.size;
        if (s0 < d1 && d0 < s1) return false;
        // Keep unclipped destination quad coordinates so scissored/off-window blits match whole blits bit-for-bit.
        int32_t dx0 = b.dst[0], dx1 = b.dst[2], sx0 = b.src[0], sx1 = b.src[2];
        int32_t dy0 = b.dst[1], dy1 = b.dst[3], sy0 = b.src[1], sy1 = b.src[3];
        if (dx0 > dx1) { int32_t t = dx0; dx0 = dx1; dx1 = t; t = sx0; sx0 = sx1; sx1 = t; }
        if (dy0 > dy1) { int32_t t = dy0; dy0 = dy1; dy1 = t; t = sy0; sy0 = sy1; sy1 = t; }
        if (dx0 < -16384 || dx1 > 16384 || dy0 < -16384 || dy1 > 16384) return false;
        overlap_resolve(d, ss.mem.vram, ss.mem.size);
        overlap_resolve(d, ds.mem.vram, ds.mem.size);
        P::TexBinding tb{};
        tb.tex.mem = ss.mem, tb.tex.fmt = ss.fmt, tb.tex.target = abi::PipeTexTarget::k2D;
        tb.tex.width = ss.width, tb.tex.height = ss.height, tb.tex.depth = 1, tb.tex.levels = 1, tb.tex.samples = 1;
        tb.tex.pitch = ss.pitch;
        for (uint8_t c = 0; c < 4; ++c) tb.tex.swizzle[c] = c;
        tb.samp.wrap[0] = tb.samp.wrap[1] = tb.samp.wrap[2] = abi::PipeWrap::kClampToEdge;
        tb.samp.min = tb.samp.mag = b.filter, tb.samp.mip = abi::PipeMipFilter::kNone;
        ImageView iv;
        uint32_t samp[4];
        const char* why = nullptr;
        if (!image_descriptor(d.isa, tb.tex, vram_mc(d, ss.mem.vram), iv, why) ||
            !sampler_descriptor(d.isa, tb, samp, why)) return false;
        if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
            !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen) || d.blit_vs_gen != d.code_gen) {
            if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
                !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen)) return false;
        }
        Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
        uint64_t v_mc = 0;
        uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
        if (!vp) return false;
        const float x0 = static_cast<float>(dx0), y0 = static_cast<float>(dy0);
        const float x1 = static_cast<float>(dx1), y1 = static_cast<float>(dy1);
        const float iw = 1.0f / static_cast<float>(ss.width), ih = 1.0f / static_cast<float>(ss.height);
        const float u0 = static_cast<float>(sx0) * iw, u1 = static_cast<float>(sx1) * iw;
        const float v0 = static_cast<float>(sy0) * ih, v1 = static_cast<float>(sy1) * ih;
        const float verts[6][8] = {
            {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y0, 0, 1, u1, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0},
            {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0}, {x0, y1, 0, 1, u0, v1, 0, 0},
        };
        __builtin_memcpy(vp, verts, sizeof verts);
        DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
        s.width = ds.width, s.height = ds.height;
        s.x0 = xs.p0, s.y0 = ys.p0, s.x1 = xs.p1, s.y1 = ys.p1;
        s.vs = d.blit_vs_mc, s.ps = d.blit_ps_mc, s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
        if (!vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
        s.vs_user_count = 4, s.vs_vgprs = 16;
        for (uint32_t i = 0; i < 8; ++i) s.ps_user[i] = iv.words[i];
        for (uint32_t i = 0; i < 4; ++i) s.ps_user[8 + i] = samp[i];
        s.ps_user_count = 12;
        s.ntargets = 1, s.shader_mask = 15;
        s.targets[0] = {vram_mc(d, ds.mem.vram), ds.pitch, 0, dfi->cb, dfi->number, dfi->swap, df.bytes, 15};
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
        if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
        ++d.hw_blits;
        return true;
    }
    const bool stencil = is_depth && (b.mask & abi::kPipeBlitStencil);
    if (stencil && (d.isa != Isa::kGfx103 || ss.samples == 1 || ss.fmt != F::kZ24UnormS8Uint ||
                    ds.fmt != ss.fmt || (b.mask & abi::kPipeBlitDepth))) {
        self->pipe_reason = "multisampled stencil blit";
        return false;
    }
    const uint32_t drx = xs.p0, dry = ys.p0, drw = xs.p1 - xs.p0, drh = ys.p1 - ys.p0;
    // 1 -> N broadcast (color only)
    if (ss.samples == 1 && ds.samples > 1) {
        if (is_depth) return false;
        const FormatInfo* dfi = nullptr;
        MsLayout dml;
        if (!target_format(ds.fmt, dfi) || P::fmt_is_integer(ds.fmt) || P::fmt_is_integer(ss.fmt) ||
            !ms_surf_ok(d, ds, ds.samples, dml) || dml.depth || !in_vram(d, ss.mem) || !ss.pitch) return false;
        overlap_resolve(d, ss.mem.vram, ss.mem.size);
        P::TexBinding tb{};
        tb.tex.mem = ss.mem, tb.tex.fmt = ss.fmt, tb.tex.target = abi::PipeTexTarget::k2D;
        tb.tex.width = ss.width, tb.tex.height = ss.height, tb.tex.depth = 1, tb.tex.levels = 1, tb.tex.samples = 1;
        tb.tex.pitch = ss.pitch;
        for (uint8_t c = 0; c < 4; ++c) tb.tex.swizzle[c] = c;
        tb.samp.wrap[0] = tb.samp.wrap[1] = tb.samp.wrap[2] = abi::PipeWrap::kClampToEdge;
        tb.samp.min = tb.samp.mag = abi::PipeFilter::kNearest, tb.samp.mip = abi::PipeMipFilter::kNone;
        ImageView iv;
        uint32_t samp[4];
        const char* why = nullptr;
        if (!image_descriptor(d.isa, tb.tex, vram_mc(d, ss.mem.vram), iv, why) ||
            !sampler_descriptor(d.isa, tb, samp, why)) return false;
        if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
            !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen) || d.blit_vs_gen != d.code_gen) {
            if (!upload(d, d.texture.vs, d.blit_vs_mc, d.blit_vs_gen) ||
                !upload(d, d.texture.ps, d.blit_ps_mc, d.blit_ps_gen)) return false;
        }
        Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
        uint64_t v_mc = 0;
        uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
        if (!vp) return false;
        const float x0 = static_cast<float>(drx), y0 = static_cast<float>(dry);
        const float x1 = static_cast<float>(drx + drw), y1 = static_cast<float>(dry + drh);
        const float iw = 1.0f / static_cast<float>(ss.width), ih = 1.0f / static_cast<float>(ss.height);
        const float u0 = xs.s0 * iw, u1 = xs.s1 * iw, v0 = ys.s0 * ih, v1 = ys.s1 * ih;
        const float verts[6][8] = {
            {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y0, 0, 1, u1, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0},
            {x0, y0, 0, 1, u0, v0, 0, 0}, {x1, y1, 0, 1, u1, v1, 0, 0}, {x0, y1, 0, 1, u0, v1, 0, 0},
        };
        __builtin_memcpy(vp, verts, sizeof verts);
        DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
        s.width = ds.width, s.height = ds.height;
        s.x0 = drx, s.y0 = dry, s.x1 = drx + drw, s.y1 = dry + drh;
        s.vs = d.blit_vs_mc, s.ps = d.blit_ps_mc, s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
        if (!vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
        s.vs_user_count = 4, s.vs_vgprs = 16;
        for (uint32_t i = 0; i < 8; ++i) s.ps_user[i] = iv.words[i];
        for (uint32_t i = 0; i < 4; ++i) s.ps_user[8 + i] = samp[i];
        s.ps_user_count = 12;
        s.samples = static_cast<uint8_t>(ds.samples), s.msaa_en = true, s.sample_mask = ~0u;
        s.ntargets = 1, s.shader_mask = 15;
        s.targets[0] = {dml.align_mc(vram_mc(d, ds.mem.vram)), 0, 0,
                        dfi->cb, dfi->number, dfi->swap, P::fmt_info(ds.fmt).bytes, 15, static_cast<uint8_t>(dml.sw_mode),
                        static_cast<uint16_t>(ds.layer), static_cast<uint16_t>(ds.layer)};
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
        if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
        ++d.hw_blits;
        return true;
    }
    // N -> 1 resolve or N -> N copy
    MsLayout sml;
    if (!ms_surf_ok(d, ss, ss.samples, sml)) return false;
    const bool to_ms = ds.samples > 1;
    if (to_ms && ds.samples != ss.samples) return false;
    const bool integer = !is_depth && (P::fmt_is_integer(ss.fmt) || P::fmt_is_integer(ds.fmt));
    const uint32_t kind = stencil ? 5u : is_depth ? 4u : (to_ms || integer) ? 3u : (ss.samples == 2 ? 0u : ss.samples == 4 ? 1u : 2u);
    uint64_t ps_mc = 0;
    const PixelShader* pso = ms_resolve_ps(d, kind, ps_mc);
    if (!pso) return false;
    if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen) || d.solid_vs_gen != d.code_gen) {
        if (!upload(d, d.solid.vs, d.solid_vs_mc, d.solid_vs_gen)) return false;
        pso = ms_resolve_ps(d, kind, ps_mc);
        if (!pso) return false;
    }
    // Source T# as k2DMSArray (raw for identical sRGB N->N copy)
    const bool raw_srgb = !is_depth && to_ms && ds.fmt == ss.fmt && P::fmt_info(ss.fmt).srgb;
    const F sfmt = !raw_srgb ? ss.fmt : ss.fmt == F::kB8G8R8A8Srgb ? F::kB8G8R8A8Unorm : F::kR8G8B8A8Unorm;
    P::Texture stex{};
    stex.mem = ss.mem, stex.fmt = sfmt, stex.target = abi::PipeTexTarget::k2DMSArray;
    stex.width = ss.tex_width, stex.height = ss.tex_height, stex.depth = ss.depth, stex.levels = 1;
    stex.stencil = stencil;
    stex.samples = ss.samples, stex.driver_layout = true, stex.layers = ss.depth;
    for (uint8_t c = 0; c < 4; ++c) stex.swizzle[c] = c;
    ImageView iv;
    const char* why = nullptr;
    if (!image_descriptor(d.isa, stex, vram_mc(d, ss.mem.vram), iv, why)) return false;
    const FormatInfo* dfi = nullptr;
    MsLayout dml;
    if (is_depth) {
        if (to_ms) {
            if (!ms_surf_ok(d, ds, ds.samples, dml) || !dml.depth) return false;
        } else {
            if ((ds.fmt != F::kZ24UnormS8Uint && ds.fmt != F::kZ32Float && ds.fmt != F::kZ32FloatS8X24Uint) ||
                ds.tiling || ds.driver_zs || !ds.pitch || ds.layers != 1 || !in_vram(d, ds.mem)) return false;
        }
    } else {
        const F dfmt = raw_srgb ? sfmt : ds.fmt;
        if (!target_format(dfmt, dfi)) return false;
        if (to_ms) {
            if (!ms_surf_ok(d, ds, ds.samples, dml) || dml.depth) return false;
        } else {
            if (ds.tiling || ds.driver_zs || !ds.pitch || (ds.pitch & 255) || ds.layers != 1 ||
                !in_vram(d, ds.mem) || (vram_mc(d, ds.mem.vram) & 255)) return false;
            overlap_resolve(d, ds.mem.vram, ds.mem.size);
        }
    }
    const uint32_t passes = to_ms ? ds.samples : 1u;
    for (uint32_t pass = 0; pass < passes; ++pass) {
        DrawState s{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
        s.width = ds.width, s.height = ds.height;
        s.x0 = drx, s.y0 = dry, s.x1 = drx + drw, s.y1 = dry + drh;
        if (is_depth) {
            s.ntargets = 1, s.shader_mask = 0;
            if (to_ms) {
                s.depth = dml.align_mc(vram_mc(d, ds.mem.vram));
                s.z_slice_start = s.z_slice_max = static_cast<uint16_t>(ds.layer);
                s.z_format_db = dml.db_fmt;
                if (stencil) s.stencil = s.depth + dml.s_off;
            } else if (stencil) {
                if (!acquire_planes(d, ds, ds, 0, true, !drx && !dry && drw == ds.width && drh == ds.height)) return false;
                s.depth = d.mc + d.render;
                s.stencil = d.mc + d.s_offset;
            } else {
                DepthLayout dl;
                const P::Surface zs = host_surface(d, ds);
                if (!dl.init(d.isa, d.read(d.regs.gb_addr_config), zs.width, zs.height) ||
                    dl.bytes > d.render_bytes / 2 || !depth_acquire(d, zs, dl)) return false;
                s.depth = d.mc + d.render;
            }
            if (stencil) {
                s.depth_test = s.depth_write = false;
                clear_stencil_state(s, 0, 255);
            } else s.depth_test = true, s.depth_write = true, s.depth_func = abi::PipeCompare::kAlways;
        } else {
            s.ntargets = 1, s.shader_mask = 15;
            if (to_ms) {
                s.targets[0] = {dml.align_mc(vram_mc(d, ds.mem.vram)), 0, 0,
                                dfi->cb, dfi->number, dfi->swap, P::fmt_info(ds.fmt).bytes, 15, static_cast<uint8_t>(dml.sw_mode),
                                static_cast<uint16_t>(ds.layer), static_cast<uint16_t>(ds.layer)};
            } else {
                s.targets[0] = {vram_mc(d, ds.mem.vram), ds.pitch, 0,
                                dfi->cb, dfi->number, dfi->swap, P::fmt_info(ds.fmt).bytes, 15, 0};
            }
        }
        Frame f{d, (depth_reserve(d) + 65535u) & ~65535u};
        uint64_t v_mc = 0, img_mc = 0, cb_mc = 0, cbt_mc = 0;
        uint8_t* vp = f.alloc(6u * 32u, v_mc, 256);
        uint8_t* ip = f.alloc(kImageStride, img_mc, 256);
        uint8_t* cp = f.alloc(16, cb_mc, 16);
        uint8_t* cbt = f.alloc(16 * P::kMaxCbufs, cbt_mc, 256);
        if (!vp || !ip || !cp || !cbt || !vertex_descriptor(d.isa, v_mc, 6, s.vs_user)) return false;
        const float x0 = static_cast<float>(drx), y0 = static_cast<float>(dry);
        const float x1 = static_cast<float>(drx + drw), y1 = static_cast<float>(dry + drh);
        const float verts[6][8] = {
            {x0, y0, 0, 1, xs.s0, ys.s0, 0, 0}, {x1, y0, 0, 1, xs.s1, ys.s0, 0, 0}, {x1, y1, 0, 1, xs.s1, ys.s1, 0, 0},
            {x0, y0, 0, 1, xs.s0, ys.s0, 0, 0}, {x1, y1, 0, 1, xs.s1, ys.s1, 0, 0}, {x0, y1, 0, 1, xs.s0, ys.s1, 0, 0},
        };
        __builtin_memcpy(vp, verts, sizeof verts);
        __builtin_memset(ip, 0, kImageStride);
        for (uint32_t i = 0; i < 8; ++i) abi::wr_le32(ip + 4 * i, iv.words[i]);
        abi::wr_le32(cp, pass);
        abi::wr_le32(cp + 4, ss.layer), abi::wr_le32(cp + 8, 0), abi::wr_le32(cp + 12, 0);
        __builtin_memset(cbt, 0, 16 * P::kMaxCbufs);
        raw_descriptor(d.isa, cbt, cb_mc, 16);
        s.vs = d.solid_vs_mc, s.ps = ps_mc, s.prim = abi::PipePrim::kTriangles, s.vertices = 6;
        s.vs_user_count = 4, s.vs_vgprs = 16;
        s.ps_user[0] = static_cast<uint32_t>(img_mc), s.ps_user[1] = static_cast<uint32_t>(img_mc >> 32);
        s.ps_user[2] = static_cast<uint32_t>(cbt_mc), s.ps_user[3] = static_cast<uint32_t>(cbt_mc >> 32);
        s.ps_user_count = kPixelUserSgprs;
        s.ps_general = true, s.ps_vgprs = pso->fs.num_vgprs, s.ps_input_ena = pso->input_ena;
        s.col_format = pso->col_format, s.z_format = pso->z_format, s.db_shader = pso->db_control;
        s.vs_params = 1, s.ps_params = 1, s.ps_input_cntl[0] = 0;
        s.samples = static_cast<uint8_t>(ds.samples);
        s.msaa_en = to_ms;
        s.sample_mask = to_ms ? (1u << pass) : ~0u;
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
        if (!n || !gfx_ring_submit_async(d, d.gfx, cmd, n)) return false;
        if (is_depth && !to_ms) (stencil ? d.s_dirty : d.z_dirty) = true;
    }
    ++d.hw_blits;
    return true;
}

uint64_t pipe_tex_size(FbDev* self, const P::Texture& t) {
    if (t.samples <= 1) return 0;
    // Storage access requires linear samples from the outset.
    const auto& d = *reinterpret_cast<Device*>(self);
    if (d.isa == Isa::kGfx103 && (!d.native_msaa || (t.use & abi::kTexUseStorage))) return 0;
    // Large packed formats without native stencil copies can exceed the
    // IPC deadline if both images must be linearized in one submission.
    constexpr uint64_t maxPackedBytes = 4ull << 20;
    if (d.isa == Isa::kGfx103 && (t.use & abi::kTexUseSampled) &&
        t.fmt == F::kZ32FloatS8X24Uint &&
        uint64_t{t.width} * t.height * t.depth * t.samples * P::fmt_info(t.fmt).bytes > maxPackedBytes) return 0;
    const bool ms_t = t.target == abi::PipeTexTarget::k2D || t.target == abi::PipeTexTarget::k2DArray ||
                      t.target == abi::PipeTexTarget::k2DMS || t.target == abi::PipeTexTarget::k2DMSArray;
    MsLayout ml;
    return ms_t && t.levels == 1 && ms_layout(t.fmt, t.samples, t.width, t.height, t.depth, ml) ? ml.bytes : 0;
}

constexpr uint32_t kQSlotBytes = 256, kQSlots = 256, kQPoolBytes = kQSlotBytes * kQSlots, kQStatEnd = 128, kQRbs = 16;

struct QuerySlot {
    uint32_t off = 0, seq = 0;
};

struct RdnaQuery {
    bool fence = false, active = false;
    int8_t stat = -1;
    uint64_t* sw_counter = nullptr;
    int64_t* adj_counter = nullptr;
    QuerySlot open{};
    gpu::Vec<QuerySlot> pend;
    uint64_t total = 0, sw_begin = 0;
    int64_t adj_begin = 0;
};

bool qslot_alloc(Device& d, QuerySlot& s) {
    if (!d.qpool || d.qfree.empty()) return false;
    s.off = d.qfree.back();
    d.qfree.pop();
    s.seq = 0;
    auto* p = reinterpret_cast<volatile uint32_t*>(d.vram + d.qpool + s.off);
    for (uint32_t i = 0; i < kQSlotBytes / 4; ++i) p[i] = 0;
    d.flush();
    return true;
}

bool emit_zpass(Device& d, uint32_t off) {
    const uint64_t mc = d.mc + d.qpool + off;
    if (d.isa == Isa::kGfx11) {
        const uint32_t pm4[8] = {
            pm4_type3(0x46, 3), 56u | (1u << 8), (2u << 9) | (0xffffu << 11), 0xffffu,
            pm4_type3(0x46, 3), 57u | (1u << 8), static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32),
        };
        return gfx_ring_submit_async(d, d.gfx, pm4, 8, false);
    }
    const uint32_t pm4[4] = {pm4_type3(0x46, 3), 21u | (1u << 8), static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32)};
    return gfx_ring_submit_async(d, d.gfx, pm4, 4, false);
}

bool emit_pipestat(Device& d, uint32_t off) {
    const uint64_t mc = d.mc + d.qpool + off;
    const uint32_t pm4[6] = {pm4_type3(0x46, 1), 25u, pm4_type3(0x46, 3), 30u | (2u << 8),
                             static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32)};
    return gfx_ring_submit_async(d, d.gfx, pm4, 6, false);
}

P::Query* query_create(FbDev* self, abi::PipeQueryType type, uint32_t stream) {
    auto& d = *reinterpret_cast<Device*>(self);
    using T = abi::PipeQueryType;
    static constexpr int8_t kStatDw[abi::kPipeQueryStats] = {14, 12, 6, 8, 10, 4, 2, 0, 16, 18, 20};
    const uint32_t si = static_cast<uint32_t>(type) - abi::kPipeQueryStatFirst;
    const bool stat = si < abi::kPipeQueryStats;
    if ((type != T::kSamplesPassed && type != T::kFence && type != T::kPrimsGenerated && type != T::kPrimsWritten && !stat) ||
        stream >= S::kMaxVertexStreams || (stream && type != T::kPrimsGenerated && type != T::kPrimsWritten)) {
        self->pipe_reason = "query type";
        return nullptr;
    }
    auto* q = gpu::make<RdnaQuery>();
    if (!q) return nullptr;
    q->fence = type == T::kFence;
    if (type == T::kPrimsGenerated) q->sw_counter = &d.prims_generated[stream];
    else if (type == T::kPrimsWritten) q->sw_counter = &d.prims_written[stream];
    else if (stat) {
        if (si == 3u) q->sw_counter = &d.gs_invocations;
        else if (si == 4u) q->sw_counter = &d.gs_prims;
        else if (si == 8u) q->sw_counter = &d.tcs_patches;
        else if (si == 9u) q->sw_counter = &d.tes_invocations;
        else if (si == 10u) q->sw_counter = &d.cs_invocations;
        else {
            q->stat = kStatDw[si];
            if (si == 0u) q->adj_counter = &d.ia_verts_adj;
            else if (si == 1u) q->adj_counter = &d.ia_prims_adj;
            else if (si == 2u) q->adj_counter = &d.vs_inv_adj;
        }
    }
    return reinterpret_cast<P::Query*>(q);
}

void query_destroy(FbDev* self, P::Query* hq) {
    auto& d = *reinterpret_cast<Device*>(self);
    auto* q = reinterpret_cast<RdnaQuery*>(hq);
    if (!q) return;
    if ((q->active || !q->pend.empty()) && d.gfx.ready) (void)gfx_ring_wait_idle(d, d.gfx);
    if (q->active && !q->fence && !q->sw_counter) (void)d.qfree.push(q->open.off);
    for (const auto& s : q->pend)
        if (!q->fence && !q->sw_counter) (void)d.qfree.push(s.off);
    gpu::destroy(q);
}

bool query_begin(FbDev* self, P::Query* hq) {
    auto& d = *reinterpret_cast<Device*>(self);
    auto* q = reinterpret_cast<RdnaQuery*>(hq);
    if (!d.gfx.ready || !q || q->active || !q->pend.reserve(q->pend.size() + 1u)) return false;
    if (q->fence) return q->active = true;
    if (q->sw_counter) return q->sw_begin = *q->sw_counter, q->active = true;
    if (!qslot_alloc(d, q->open)) return false;
    if (q->adj_counter) q->adj_begin = *q->adj_counter;
    const bool ok = q->stat >= 0 ? emit_pipestat(d, q->open.off) : emit_zpass(d, q->open.off);
    if (!ok) return (void)d.qfree.push(q->open.off), false;
    return q->active = true;
}

bool query_end(FbDev* self, P::Query* hq) {
    auto& d = *reinterpret_cast<Device*>(self);
    auto* q = reinterpret_cast<RdnaQuery*>(hq);
    if (!d.gfx.ready || !q || !q->active) return false;
    if (q->sw_counter) {
        q->total += *q->sw_counter - q->sw_begin;
        q->active = false;
        return true;
    }
    if (q->fence) {
        if (q->adj_counter) q->total = static_cast<uint64_t>(static_cast<int64_t>(q->total) + (*q->adj_counter - q->adj_begin));
        gfx_ring_flush(d, d.gfx);
        q->open.seq = d.gfx.fence_seq;
        q->active = false;
        (void)q->pend.push(q->open);
        return true;
    }
    const bool ok = q->stat >= 0 ? emit_pipestat(d, q->open.off + kQStatEnd) : emit_zpass(d, q->open.off + 8u);
    if (!ok) return false;
    if (q->adj_counter) q->total = static_cast<uint64_t>(static_cast<int64_t>(q->total) + (*q->adj_counter - q->adj_begin));
    q->open.seq = d.gfx.fence_seq;
    q->active = false;
    (void)q->pend.push(q->open);
    return true;
}

QueryState query_result(FbDev* self, P::Query* hq, bool wait, uint64_t& value) {
    auto& d = *reinterpret_cast<Device*>(self);
    auto* q = reinterpret_cast<RdnaQuery*>(hq);
    auto collect = [&] {
        for (size_t i = 0; i < q->pend.size();) {
            const QuerySlot s = q->pend[i];
            if (!gfx_ring_fence_passed(d, d.gfx, s.seq)) {
                ++i;
                continue;
            }
            if (!q->fence) {
                d.invalidate();
                const auto* p = reinterpret_cast<const volatile uint32_t*>(d.vram + d.qpool + s.off);
                auto u64 = [&](uint32_t w) { return abi::le32_to_cpu(p[w]) | (uint64_t{abi::le32_to_cpu(p[w + 1u])} << 32); };
                if (q->stat >= 0) {
                    q->total += u64(kQStatEnd / 4u + static_cast<uint32_t>(q->stat)) - u64(static_cast<uint32_t>(q->stat));
                } else {
                    for (uint32_t rb = 0; rb < kQRbs; ++rb) {
                        const uint64_t b = u64(rb * 4u), e = u64(rb * 4u + 2u);
                        if ((b >> 63) && (e >> 63)) q->total += e - b;
                    }
                }
                (void)d.qfree.push(s.off);
            }
            q->pend[i] = q->pend.back();
            q->pend.pop();
        }
        return q->pend.empty();
    };
    if (!collect()) {
        if (!wait && d.gfx.ready) return QueryState::kPending;
        if (!gfx_ring_wait_idle(d, d.gfx) || !collect()) return QueryState::kLost;
    }
    value = q->total;
    return QueryState::kReady;
}

// Keep staging in the same fenced arena as draw descriptors. On wrap
// Frame waits for all prior readers before reusing the low BAR pages.
bool high_write(FbDev* self, uint64_t off, const void* src, uint32_t bytes) {
    auto& d = *reinterpret_cast<Device*>(self);
    if (!d.gfx.ready || !d.high_range(off, bytes)) return false;
    // Pack narrow mip rows into the same submission as subsequent writes
    // or a draw. Large uploads use the staging arena to limit ring pressure.
    if (src && bytes && bytes <= 4096 && !((off | bytes) & 3u))
        return gfx_ring_write(d, d.gfx, off, src, bytes);
    Frame frame{d, (depth_reserve(d) + 65535u) & ~65535u};
    auto* in = static_cast<const uint8_t*>(src);
    const uint32_t limit = src ? kGfxStageBytes : kGfxClearBytes;
    while (bytes) {
        const uint32_t n = bytes < limit ? bytes : limit;
        uint64_t mc = 0;
        if (in) {
            auto* stage = frame.alloc(n, mc, 16);
            if (!stage) return false;
            __builtin_memcpy(stage, in, n);
            in += n;
        }
        if (!gfx_ring_upload(d, d.gfx, off, mc, n, !src)) return false;
        off += n;
        bytes -= n;
    }
    return true;
}

bool high_read(FbDev* self, uint64_t off, void* dst, uint32_t bytes) {
    auto& d = *reinterpret_cast<Device*>(self);
    if (!dst || !d.gfx.ready || !d.high_range(off, bytes)) return false;
    if (!bytes) return true;
    Frame frame{d, (depth_reserve(d) + 65535u) & ~65535u};
    uint64_t mc;
    auto* stage = frame.alloc(bytes < kGfxStageBytes ? bytes : kGfxStageBytes, mc, 16);
    if (!stage) return false;
    auto* out = static_cast<uint8_t*>(dst);
    while (bytes) {
        const uint32_t n = bytes < kGfxStageBytes ? bytes : kGfxStageBytes;
        if (!gfx_ring_download(d, d.gfx, off, mc, n)) return false;
        d.invalidate();
        readback(d, out, stage, n);
        out += n;
        off += n;
        bytes -= n;
    }
    return true;
}

uint64_t rdna_fence(FbDev* self) {
    auto& d = *reinterpret_cast<Device*>(self);
    gfx_ring_flush(d, d.gfx);
    return d.gfx.ready ? d.gfx.wptr : 0;
}

bool rdna_fence_passed(FbDev* self, uint64_t token) {
    auto& d = *reinterpret_cast<Device*>(self);
    return token <= d.gfx.done_wptr || !d.gfx.ready || gfx_ring_fence_passed(d, d.gfx, static_cast<uint32_t>(token));
}

} // namespace

P::Shader* graphics_create(Device& d, const S::Module& ir) {
    const bool ok_stage = ir.stage == S::Stage::kVertex || ir.stage == S::Stage::kFragment ||
                          ir.stage == S::Stage::kGeometry || ir.stage == S::Stage::kTessCtrl ||
                          ir.stage == S::Stage::kTessEval;
    if (!d.base.pipe_draw || !ok_stage) {
        d.base.pipe_reason = "graphics stage";
        return nullptr;
    }
    auto* p = gpu::make<Program>();
    if (!p) return nullptr;
    p->ir = &ir;
    // Pixel shaders without storage images compile once for the common key to report refusals early.
    if (ir.stage == S::Stage::kFragment && ir.images.empty()) {
        const char* why = nullptr;
        if (!pixel_variant(d, *p, PixelKey{}, S::LinearImages{}, why)) {
            d.base.pipe_reason = why;
            gpu::destroy(p);
            return nullptr;
        }
    }
    return reinterpret_cast<P::Shader*>(p);
}

void graphics_destroy(P::Shader* sh) {
    // Merged variants borrow the stage IR pointers as keys. Evict them
    // before any of those addresses can be reused for a different shader.
    const auto* ir = prog(sh)->ir;
    for (auto& e : g_tess_cache.entries)
        if (e.vs_ir == ir || e.tcs_ir == ir || e.tes_ir == ir) e = {};
    for (auto& e : g_gs_cache.entries)
        if (e.vs_ir == ir || e.tcs_ir == ir || e.tes_ir == ir || e.gs_ir == ir) e = {};
    gpu::destroy(prog(sh));
}

void attach_pipe3d(Device& d) {
    d.cache_addr_config();
    if (!d.code) {
        for (uint32_t size = 4u << 20; size >= (256u << 10); size >>= 1)
            if ((d.code = d.alloc(size, 65536))) {
                d.code_bytes = size;
                break;
            }
        if (!d.code) return;
    }
    if (!d.qpool && (d.qpool = d.alloc(kQPoolBytes, 4096))) {
        for (uint32_t i = 0; i < kQSlots; ++i) (void)d.qfree.push(i * kQSlotBytes);
    }
    auto& b = d.base;
    b.pipe_caps = [](FbDev* self, abi::PipeCaps& c) {
        // Software runs what the driver declines when surfaces are linear.
        gpu::sw::sw_pipe_caps(c);
        if (reinterpret_cast<Device*>(self)->isa == Isa::kGfx103) {
            c.features2 |= abi::kPipeFeat2StencilTarget;
            c.max_aniso = 16;
        }
        c.sample_counts &= 1u | 2u | 4u | 8u;
        c.samples_bits = 64;
        if (c.max_cs_threads > 1024) c.max_cs_threads = 1024;
        if (c.max_cs_size_x > 1024) c.max_cs_size_x = 1024;
        if (c.max_cs_size_y > 1024) c.max_cs_size_y = 1024;
        if (c.max_cs_size_z > 1024) c.max_cs_size_z = 1024;
        if (c.max_cs_shared > 65536) c.max_cs_shared = 65536;
    };
    b.pipe_fmt_caps = [](FbDev* self, abi::PipeFmt f) {
        uint32_t caps = gpu::sw::sw_pipe_fmt_caps(f);
        if (reinterpret_cast<Device*>(self)->isa != Isa::kGfx11) return caps;
        MsLayout ml;
        if (ms_layout(f, 4, 64, 64, 1, ml)) caps |= abi::kFmtCapMultisample;
        else caps &= ~abi::kFmtCapMultisample;
        return caps;
    };
    b.pipe_draw_supported = supported;
    b.pipe_draw = draw;
    if (d.high_end > d.high_start) {
        b.high_start = d.high_start;
        b.high_end = d.high_end;
        b.high_write = high_write;
        b.high_read = high_read;
    }
    b.pipe_clear = clear;
    b.pipe_blit = pipe_blit;
    b.pipe_blit_region = pipe_blit_region;
    b.pipe_tex_size = pipe_tex_size;
    b.pipe_tex_views = true;
    b.pipe_2d_pitch = 256;
    b.pipe_tex_linear = true;
    b.pipe_ms_linear = d.isa == Isa::kGfx103;
    if (b.pipe_ms_linear) b.pipe_ms_linearize = linearize_ms;
    b.pipe_cpu_upload = true;
    b.tex_pitch_align = 256;
    b.pipe_tex_row_align = 256; // the CB and texture unit take linear rows at 256 bytes
    // A vertex or uniform upload needs ordered access to its own range.
    // Preserve resident depth tiles across unrelated writes.
    if (d.isa == Isa::kGfx103) {
        b.pipe_write = [](FbDev* self, uint64_t dst, const void* data, uint32_t bytes) {
            auto& dev = *reinterpret_cast<Device*>(self);
            if (dev.high_range(dst, bytes)) return high_write(self, dst, data, bytes);
            if (!dev.gpu_range(dst, bytes)) return false;
            if (!bytes) return true;
            if (!dev.gfx.ready) return false;
            ++dev.gfx.uploads;
            const uintptr_t addr = host_address(dev, dst);
            if (depth_overlaps(dev, addr, bytes) && !depth_resolve(dev)) return false;
            if (dev.gfx.overlaps(dst, bytes)) {
                if (bytes && !((dst | bytes) & 3))
                    return gfx_ring_write(dev, dev.gfx, dst, data, bytes);
                // DMA_DATA accepts byte lengths, including odd index tails.
                // Keep its source in the same fenced arena as draw descriptors.
                Frame frame{dev, (depth_reserve(dev) + 65535u) & ~65535u};
                uint64_t src;
                if (bytes && bytes <= kGfxStageBytes) {
                    if (auto* stage = frame.alloc(bytes, src, 16)) {
                        __builtin_memcpy(stage, data, bytes);
                        return gfx_ring_upload(dev, dev.gfx, dst, src, bytes);
                    }
                }
                ++dev.gfx.upload_waits;
                if (!gfx_ring_wait_idle(dev, dev.gfx)) return false;
            }
            __builtin_memcpy(reinterpret_cast<void*>(addr), data, bytes);
            return true;
        };
    }
    b.hw_flush = [](FbDev* self) {
        auto& dev = *reinterpret_cast<Device*>(self);
        gfx_ring_flush(dev, dev.gfx);
    };
    b.hw_fence = rdna_fence;
    b.hw_fence_passed = rdna_fence_passed;
    if (d.qpool) {
        b.pipe_query_create = query_create;
        b.pipe_query_destroy = query_destroy;
        b.pipe_query_begin = query_begin;
        b.pipe_query_end = query_end;
        b.pipe_query_result = query_result;
    }
    d.wait_gfx = [](Device& dev) { return !dev.gfx.ready || gfx_ring_wait_idle(dev, dev.gfx); };
    // Every CPU or software access waits for the GPU first: write back the tiles.
    b.hw_wait_idle = [](FbDev* self) {
        auto& dev = *reinterpret_cast<Device*>(self);
        if (dev.gfx.ready && !gfx_ring_wait_idle(dev, dev.gfx)) return;
        if (dev.z_dirty) ++dev.z_idle;
        (void)depth_resolve(dev);
    };
    b.pipe_resolve_host = [](FbDev* self, uintptr_t ptr, uint64_t size) {
        auto& dev = *reinterpret_cast<Device*>(self);
        const uintptr_t addr = ptr < self->vram_bytes ? static_cast<uintptr_t>(host_address(dev, ptr)) : ptr;
        if (dev.z_dirty && depth_overlaps(dev, addr, size)) ++dev.z_host;
        return depth_resolve_host(dev, addr, size);
    };
    b.pipe_cpu_wrote = [](FbDev* self, uint64_t off, uint64_t size) {
        auto& dev = *reinterpret_cast<Device*>(self);
        depth_invalidate(dev, static_cast<uintptr_t>(host_address(dev, off)), size);
    };
    b.hw_vram_free = [](FbDev* self, uint64_t off, uint64_t size) {
        auto& dev = *reinterpret_cast<Device*>(self);
        depth_invalidate(dev, reinterpret_cast<uintptr_t>(self->pixels) + off, size);
    };
    b.hw_3d_accel = true;
    b.hw_depth24 = true;
    d.graphics_info = "pipe_draw";
}

} // namespace fb::rdna
