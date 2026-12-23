// Intel multisampled surfaces: layout, clears, copies and resolves
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Multisampled textures live in the driver's layout only (FbDev::pipe_tex_size), all Y-tiled and without compression:
//  - colour (MSFMT_MSS) is an array slice per sample, so each sample can also be addressed as a surface of its own;
//  - depth and stencil (MSFMT_DEPTH_STENCIL) are single surfaces whose 2x2 pixel blocks are repeated once per sample,
//    sx blocks wide and sy blocks high; stencil follows depth.
// Gen6 interleaves colour as well (HwCaps::ms_blocks) and keeps stencil with depth.
// Gen12 images are whole tiles, Gen7 derives the rows between them itself (target_rows). Array layers follow each other by
// aspect: all depth layers, then all stencil layers.

#include "render.h"
#include "core/mem.h"

namespace fb::INTEL_NS {

namespace {

namespace P = gpu::pipe;

uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

struct MsImage {
    uint32_t pitch = 0, rows = 0;
    bool w_tiled = false;
    uint64_t bytes(uint32_t n) const { // whole tiles for n images, see create_tiled()
        return uint64_t{pitch} * (w_tiled ? align(rows * n, 64) / 2 : align(rows * n, 32));
    }
};

// log2 of the interleaved samples per pixel in x and y (isl_msaa_interleaved_scale_px_to_sa)
void zs_log2(uint32_t samples, uint32_t l[2]) {
    const auto n = static_cast<uint32_t>(__builtin_ctz(samples));
    l[0] = (n + 1) / 2, l[1] = n / 2;
}

// Images of an array layer: a colour image per sample unless they are interleaved
uint32_t images(const Device& d, bool color, uint32_t samples) { return color && !hw_caps(d).ms_blocks ? samples : 1; }

// The sampler of Gen6 has the layers of such heights 4 rows further apart (isl_calc_array_pitch_el_rows_gfx4_2d)
uint32_t odd_rows(const Device& d, uint32_t height) { return hw_caps(d).ms_blocks && height % 4 == 1 ? 4 : 0; }

// One sample of a colour image, all samples of an interleaved one
MsImage image(const Device& d, uint32_t w, uint32_t h, uint32_t samples, ShadowKind kind, uint32_t bytes) {
    const uint32_t more = odd_rows(d, h);
    if (images(d, kind == ShadowKind::kColor, samples) == 1) {
        uint32_t l[2];
        zs_log2(samples, l);
        w = align(w, 2) << l[0], h = align(h, 2) << l[1];
    }
    const bool wt = kStencilW && kind == ShadowKind::kStencil;
    return {wt ? align(w, 64) * 2 : align(w * bytes, 128), target_rows(d, kind, h) + more, wt};
}

uint64_t texture_bytes(const Device& d, P::PipeFmt f, uint32_t w, uint32_t h, uint32_t layers, uint32_t samples) {
    Aspect a;
    if (P::fmt_info(f).kind != P::kDepth)
        return fmt_render(f) ? image(d, w, h, samples, ShadowKind::kColor, P::fmt_info(f).bytes).bytes(images(d, true, samples) * layers) : 0;
    if (!target_aspect(f, ShadowKind::kDepth, hw_caps(d).zs_combined, a)) return 0;
    const uint64_t depth = image(d, w, h, samples, ShadowKind::kDepth, a.bytes).bytes(layers);
    return depth + (!hw_caps(d).zs_combined && aspect(f, ShadowKind::kStencil, a) ? image(d, w, h, samples, ShadowKind::kStencil, a.bytes).bytes(layers) : 0);
}

// Where the stencil layers begin, behind those of depth
uint64_t stencil_offset(const Device& d, P::PipeFmt f, uint32_t w, uint32_t h, uint32_t layers, uint32_t samples) {
    Aspect z;
    return aspect(f, ShadowKind::kDepth, z) ? image(d, w, h, samples, ShadowKind::kDepth, z.bytes).bytes(layers) : 0;
}

// Single-sampled view of one sample of a colour surface
HwSurf slice(const HwSurf& s, uint32_t i) {
    HwSurf h = s;
    h.samples = 1, h.layer *= s.samples;
    h = layer_of(h, i);
    h.qpitch = 0, h.bytes = 0;
    return h;
}

// The texels in memory of a surface with l = log2 of the samples interleaved in x and y
void texels(const Device& d, HwSurf& s, const uint32_t l[2]) {
    s.interleaved = false;
    if (s.samples < 2) return;
    s.height = (align(s.height, 2) << l[1]) + odd_rows(d, s.height);
    s.width = align(s.width, 2) << l[0], s.samples = 1, s.bytes = 0;
}

// Destination pixels p0 .. p1 - 1 of one axis, read from scale * p + offset
struct Axis {
    int64_t p0, p1, offset;
    int32_t scale;
    Axis(int32_t d0, int32_t d1, int32_t s0, int32_t s1, uint32_t clip, uint32_t clipn, uint32_t dlim, uint32_t slim) {
        const bool mirror = int64_t{d1} - d0 != int64_t{s1} - s0;
        scale = mirror ? -1 : 1, offset = mirror ? int64_t{s0} + d0 - 1 : int64_t{s0} - d0;
        p0 = d0 < d1 ? d0 : d1, p1 = d0 < d1 ? d1 : d0;
        auto lo = [&](int64_t v) { p0 = p0 > v ? p0 : v; };
        auto hi = [&](int64_t v) { p1 = p1 < v ? p1 : v; };
        lo(clip), hi(int64_t{clip} + clipn), hi(dlim);
        if (mirror) lo(offset - slim + 1), hi(offset + 1);
        else lo(-offset), hi(slim - offset);
    }
    bool empty() const { return p0 >= p1; }
    uint32_t at() const { return static_cast<uint32_t>(p0); }
    uint32_t size() const { return static_cast<uint32_t>(p1 - p0); }
    uint32_t src() const { return static_cast<uint32_t>(scale > 0 ? p0 + offset : offset - p1 + 1); } // lowest source pixel
};

// Texels of one aspect between dst and src, which rect_copy_zs() gets as c. Where only one has stencil in the depth buffer, the
// other is a copy that has it there as well.
template <class Copy> bool zs_texels(Device& d, const P::Surface& dst, const P::Surface& src, ShadowKind kind, ZsCopy& c, Copy copy) {
    Aspect da, sa;
    if (!aspect(dst.fmt, kind, da) || !aspect(src.fmt, kind, sa)) return false;
    const bool stencil = kind == ShadowKind::kStencil, to = zs_combined(d, dst), from = zs_combined(d, src);
    const bool lend_dst = stencil && !to && from, lend_src = stencil && to && !from, both = to || lend_dst;
    if (both) c.mask = da.mask;
    const uint8_t read = stencil && (from || lend_src) ? sa.channel : 0, written = stencil && both ? da.channel : 0;
    if (!target_aspect(dst.fmt, kind, both, da) || !target_aspect(src.fmt, kind, from || lend_src, sa)) return false;
    if (stencil) stencil_wrote(d, dst.mem);
    const bool full = !both && c.r.w == dst.width && c.r.h == dst.height;
    if (!(lend_src ? borrow(d, src, {src.width, src.height, src.layers}, gpu::pipe::kMaxTargets, c.src) : zs_target(d, src, kind, false, false, c.src)) ||
        !(lend_dst ? borrow(d, dst, {dst.width, dst.height, dst.layers}, gpu::pipe::kMaxTargets, c.dst) : zs_target(d, dst, kind, true, full, c.dst)))
        return false;
    copy();
    c.dst.format = da.view, c.src.format = sa.view, c.dst.integer = c.src.integer = true;
    if (read != written) c.src.swizzle[written] = static_cast<uint8_t>(4 + read);
    return rect_copy_zs(d, c) && (!lend_dst || give_back(d, dst, c.dst));
}

bool zs_aspect_blit(Device& d, const P::Surface& dst, const P::Surface& src, ShadowKind kind, const Axis& x, const Axis& y) {
    Aspect da, sa;
    if (!aspect(dst.fmt, kind, da) || !aspect(src.fmt, kind, sa) || da.hw != sa.hw) return false;
    ZsCopy c;
    c.r = {x.at(), y.at(), x.size(), y.size()};
    zs_log2(dst.samples, c.dl), zs_log2(src.samples, c.sl);
    c.scale[0] = x.scale, c.scale[1] = y.scale;
    c.offset[0] = static_cast<int32_t>(x.offset), c.offset[1] = static_cast<int32_t>(y.offset);
    return zs_texels(d, dst, src, kind, c, [&] { texels(d, c.dst, c.dl), texels(d, c.src, c.sl); });
}

// Every sample of interleaved colour surfaces, or sample 0 for a destination without
bool color_blocks_blit(Device& d, const HwSurf& dst, const HwSurf& src, const Axis& x, const Axis& y) {
    ZsCopy c;
    c.dst = dst, c.src = src, c.r = {x.at(), y.at(), x.size(), y.size()};
    zs_log2(dst.samples, c.dl), zs_log2(src.samples, c.sl);
    c.scale[0] = x.scale, c.scale[1] = y.scale;
    c.offset[0] = static_cast<int32_t>(x.offset), c.offset[1] = static_cast<int32_t>(y.offset);
    texels(d, c.dst, c.dl), texels(d, c.src, c.sl);
    return rect_copy_zs(d, c);
}

// Depth of b into the depth buffer of another format or size, as a value
bool depth_blit(Device& d, const P::Surface& dst, const P::Surface& src, const P::Blit& b, const P::Rect& dr) {
    Aspect a;
    HwSurf to, from;
    const bool full = !zs_combined(d, dst) && dr.w == dst.width && dr.h == dst.height, one = zs_combined(d, src);
    if (!target_aspect(src.fmt, ShadowKind::kDepth, one, a) || !zs_target(d, src, ShadowKind::kDepth, false, false, from) ||
        !zs_target(d, dst, ShadowKind::kDepth, true, full, to))
        return false;
    from.format = fmt_tex(src.fmt == P::PipeFmt::kZ32FloatS8X24Uint && !one ? P::PipeFmt::kZ32Float : src.fmt);
    return rect_blit(d, to, dr, from, b, b.filter, false, true);
}

// Texels of one aspect as they are
bool aspect_blit_scaled(Device& d, const P::Surface& dst, const P::Surface& src, ShadowKind kind, const P::Blit& b, const P::Rect& dr) {
    ZsCopy c;
    c.r = dr, c.scaled = true;
    c.steps[0] = P::blit_steps(b, 0, dr.x, dr.x + dr.w, src.width), c.steps[1] = P::blit_steps(b, 1, dr.y, dr.y + dr.h, src.height);
    return zs_texels(d, dst, src, kind, c, [] {});
}

// Blits within one image are defined where source and destination are apart.
bool apart(const P::Surface& dst, const P::Surface& src, const P::Blit& b) {
    if (!same_image(dst, src)) return true;
    auto clear = [&](uint32_t i) {
        const int32_t d0 = b.dst[i] < b.dst[i + 2] ? b.dst[i] : b.dst[i + 2], d1 = b.dst[i] < b.dst[i + 2] ? b.dst[i + 2] : b.dst[i];
        const int32_t s0 = b.src[i] < b.src[i + 2] ? b.src[i] : b.src[i + 2], s1 = b.src[i] < b.src[i + 2] ? b.src[i + 2] : b.src[i];
        return d1 <= s0 || s1 <= d0;
    };
    return is_native(dst) && (clear(0) || clear(1)); // linear ones share a shadow
}

// Depth or stencil between surfaces of other sizes or depth formats. The linear filter reduces depth alone.
bool zs_blit_scaled(Device& d, const P::Surface& dst, const P::Surface& src, const P::Blit& b) {
    const bool depth = b.mask & abi::kPipeBlitDepth, stencil = b.mask & abi::kPipeBlitStencil;
    if ((stencil && (b.filter != abi::PipeFilter::kNearest || !has_stencil(src) || !has_stencil(dst))) || !apart(dst, src, b)) return false;
    const P::BlitSpan x = P::blit_span(b, 0, dst.width, src.width), y = P::blit_span(b, 1, dst.height, src.height);
    if (x.empty() || y.empty()) return true;
    const P::Rect dr{x.p0, y.p0, x.p1 - x.p0, y.p1 - y.p0};
    const bool texels = dst.fmt == src.fmt && b.filter == abi::PipeFilter::kNearest;
    return (!depth || (texels ? aspect_blit_scaled(d, dst, src, ShadowKind::kDepth, b, dr) : depth_blit(d, dst, src, b, dr))) &&
           (!stencil || aspect_blit_scaled(d, dst, src, ShadowKind::kStencil, b, dr));
}

} // namespace

uint64_t ms_tex_size(const Device& d, const P::Texture& t) {
    const HwCaps& hw = hw_caps(d);
    const bool color = P::fmt_info(t.fmt).kind != P::kDepth;
    if (t.samples < 2 || !(hw.samples & t.samples) || t.depth * images(d, color, t.samples) > hw.max_layers)
        return 0; // the surface state counts slices
    // Copies see the texels of all samples as one surface. The sampler and targets take formats of 64 bits (isl_format.c).
    if (hw.ms_blocks && (P::fmt_info(t.fmt).bytes > 8 || t.width * 2 > hw.max_dim || t.height * 2 + 4 > hw.max_dim)) return 0;
    const uint64_t end = ms_plane_bytes(d, t), hiz = color || hw.zs_combined || !end ? 0 : hiz_size(d, t);
    return hiz ? hiz_start(end) + hiz : end;
}

uint64_t ms_plane_bytes(const Device& d, const P::Texture& t) {
    return texture_bytes(d, t.fmt, t.width, t.height, t.depth, t.samples);
}

bool ms_tex_surface(const Device& d, const P::Texture& t, HwSurf& out) {
    const bool color = P::fmt_info(t.fmt).kind != P::kDepth;
    const ShadowKind kind = color ? ShadowKind::kColor : t.stencil ? ShadowKind::kStencil : ShadowKind::kDepth;
    Aspect a;
    if (!target_aspect(t.fmt, kind, hw_caps(d).zs_combined, a)) return false;
    const MsImage m = image(d, t.width, t.height, t.samples, hw_caps(d).zs_combined && !color ? ShadowKind::kDepth : kind, a.bytes);
    const uint64_t start = t.stencil && !hw_caps(d).zs_combined ? stencil_offset(d, t.fmt, t.width, t.height, t.depth, t.samples) : 0;
    out.addr = pool_gtt(d) + t.mem.vram + start, out.bytes = t.mem.size - start;
    // the depth of a packed 64-bit format is an R32_FLOAT surface of its own where stencil is apart
    if (!t.stencil) out.format = fmt_tex(t.fmt == P::PipeFmt::kZ32FloatS8X24Uint && !hw_caps(d).zs_combined ? P::PipeFmt::kZ32Float : t.fmt);
    out.pitch = m.pitch, out.qpitch = m.rows, out.samples = t.samples, out.interleaved = !color, out.tiled_y = true;
    out.mip_rows = !color;
    return true;
}

uint64_t ms_r8_bytes(const Device& d, const P::Texture& t) {
    return image(d, t.width, t.height, t.samples, ShadowKind::kDepth, 1).bytes(layer_count(t));
}

bool ms_r8_surface(const Device& d, const P::Texture& t, uint64_t gtt, HwSurf& out) {
    const MsImage m = image(d, t.width, t.height, t.samples, ShadowKind::kDepth, 1);
    out.addr = gtt, out.bytes = m.bytes(layer_count(t)), out.format = fmt_uint_alias(1), out.pitch = m.pitch, out.qpitch = m.rows;
    out.samples = t.samples, out.interleaved = out.tiled_y = out.mip_rows = true;
    return true;
}

bool ms_r8_copy(Device& d, const P::Texture& t, uint64_t gtt) {
    P::Surface z;
    z.mem = t.mem, z.fmt = t.fmt, z.width = t.width, z.height = t.height, z.samples = t.samples, z.depth = t.depth, z.layers = 1;
    uint32_t l[2];
    zs_log2(t.samples, l);
    gpu::Vec<CopyRect> list;
    for (z.layer = 0; z.layer < layer_count(t); ++z.layer) {
        CopyRect c;
        if (!ms_target(d, z, ShadowKind::kStencil, c.src) || !ms_r8_surface(d, t, gtt, c.dst)) return false;
        texels(d, c.src, l), c.src.format = fmt_uint_alias(1), c.src.integer = true;
        const uint32_t row = z.layer * c.dst.qpitch, above = row / 32 * 32; // whole tiles
        c.w = c.src.width, c.h = c.src.height, c.dy = row - above;
        c.dst.addr += uint64_t{above} * c.dst.pitch, c.dst.width = c.w, c.dst.height = c.dy + c.h, c.dst.integer = true;
        c.dst.samples = 1, c.dst.qpitch = 0, c.dst.bytes = 0, c.dst.interleaved = c.dst.mip_rows = false;
        if (!list.push(c)) return false;
    }
    return rect_copies(d, list.data(), static_cast<uint32_t>(list.size()));
}

bool ms_target(const Device& d, const P::Surface& s, ShadowKind kind, HwSurf& out) {
    Aspect a;
    if (!target_aspect(s.fmt, kind, hw_caps(d).zs_combined, a)) return false;
    const bool color = kind == ShadowKind::kColor;
    if (!color && hw_caps(d).zs_combined) kind = ShadowKind::kDepth;
    const MsImage m = image(d, s.width, s.height, s.samples, kind, a.bytes);
    out = HwSurf{};
    out.addr = pool_gtt(d) + s.mem.vram;
    if (kind == ShadowKind::kStencil) out.addr += stencil_offset(d, s.fmt, s.width, s.height, s.depth, s.samples);
    out.format = color ? fmt_tex(s.fmt) : a.hw, out.integer = color && P::fmt_is_integer(s.fmt);
    out.width = s.width, out.height = s.height, out.pitch = m.pitch, out.qpitch = m.rows;
    out.samples = s.samples, out.tiled_y = true, out.w_tiled = m.w_tiled, out.interleaved = out.mip_rows = !color;
    out = layer_of(out, s.layer);
    // HiZ selects the array layer after setup. Only single-layer storage can omit QPitch.
    if (!color && s.depth == 1 && !out.layer) out.qpitch = 0;
    out.bytes = m.bytes(images(d, color, s.samples) * (out.layer + s.layers)), out.depth = s.layers;
    return true;
}

bool ms_clear_color(Device& d, const P::Surface& s, const P::Rect& r, const uint32_t c[4], uint8_t mask) {
    HwSurf t;
    if (!ms_target(d, s, ShadowKind::kColor, t)) return false;
    const bool blocks = hw_caps(d).ms_blocks;
    for (uint32_t i = 0; i < images(d, true, s.samples) * s.layers; ++i)
        if (!rect_clear_color(d, blocks ? layer_of(t, i) : slice(t, i), r, c, mask)) return false;
    return true;
}

// Blits of multisampled surfaces, and of one aspect of a packed depth/stencil surface; the others are left to blit_hook.
bool blit_region(Device& d, const P::Surface& dst, const P::Surface& src, const P::Blit& b) {
    const uint32_t zs = b.mask & (abi::kPipeBlitDepth | abi::kPipeBlitStencil);
    const bool ms = dst.samples > 1 || src.samples > 1;
    if (!ms && zs && (!P::unscaled(b) || dst.fmt != src.fmt)) return zs_blit_scaled(d, dst, src, b);
    if (!P::unscaled(b)) return false;
    const bool native = is_native(dst) || is_native(src), all = zs == (abi::kPipeBlitDepth | (has_stencil(dst) ? abi::kPipeBlitStencil : 0u));
    if (!ms && (!zs || (!native && (same_image(dst, src) || all)))) return false;
    const Axis x(b.dst[0], b.dst[2], b.src[0], b.src[2], b.clip.x, b.clip.w, dst.width, src.width);
    const Axis y(b.dst[1], b.dst[3], b.src[1], b.src[3], b.clip.y, b.clip.h, dst.height, src.height);
    if (x.empty() || y.empty()) return true;
    if (!ms && same_image(dst, src)) {
        if (x.scale > 0 && y.scale > 0)
            return native_move(d, dst, {x.at(), y.at(), x.size(), y.size()}, src, {x.src(), y.src(), x.size(), y.size()},
                               all ? 0 : zs == abi::kPipeBlitDepth ? abi::kPipeCopyDepth : abi::kPipeCopyStencil);
        if (!apart(dst, src, b)) return false;
    }
    if (zs)
        return (!(zs & abi::kPipeBlitDepth) || zs_aspect_blit(d, dst, src, ShadowKind::kDepth, x, y)) &&
               (!(zs & abi::kPipeBlitStencil) || zs_aspect_blit(d, dst, src, ShadowKind::kStencil, x, y));

    const P::Rect dr{x.at(), y.at(), x.size(), y.size()}, sr{x.src(), y.src(), x.size(), y.size()};
    const bool mx = x.scale < 0, my = y.scale < 0, integer = P::fmt_is_integer(src.fmt);
    if (integer != P::fmt_is_integer(dst.fmt)) return false;
    HwSurf to, from;
    if (!draw_target(d, dst, false, to)) return false;
    if (src.samples > 1 ? !ms_target(d, src, ShadowKind::kColor, from) : !read_source(d, src, from)) return false;
    if (dst.samples == 1 && !integer) {
        if (!rect_resolve(d, to, dr, from, src.samples, sr, mx, my)) return false;
        shadows_gpu_wrote(d, dst.mem);
        return true;
    }
    Aspect raw;
    const bool same = dst.fmt == src.fmt && aspect(dst.fmt, ShadowKind::kColor, raw);
    if (same) to.format = from.format = raw.view, to.integer = from.integer = true;
    const bool blocks = hw_caps(d).ms_blocks;
    if (blocks && !color_blocks_blit(d, to, from, x, y)) return false;
    for (uint32_t i = 0; i < dst.samples && !blocks; ++i)
        if (!rect_blit(d, dst.samples > 1 ? slice(to, i) : to, dr, src.samples > 1 ? slice(from, i) : from, sr,
                       abi::PipeFilter::kNearest, to.integer, mx, my))
            return false;
    if (dst.samples == 1) shadows_gpu_wrote(d, dst.mem);
    return true;
}

} // namespace fb::INTEL_NS
