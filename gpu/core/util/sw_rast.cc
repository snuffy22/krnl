// Software 3D triangle rasterizer with Z-buffer and texture sampling
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/util/sw_rast.h"
#include "abi/endian.h"

namespace gpu::core::util {
namespace {

// Screen coordinates and depth are clamped so int32 span arithmetic cannot overflow or trap.
constexpr int32_t kCoordLimit = 16384;
inline int32_t clamp_coord(int32_t v) { return v < -kCoordLimit ? -kCoordLimit : (v >= kCoordLimit ? kCoordLimit - 1 : v); }
inline int32_t clamp_z16(int32_t z) { return z < 0 ? 0 : (z > 65535 ? 65535 : z); }

// trunc(a * b / den) for |a| <= 65535, 0 <= b <= 32767, 0 < den <= 32768, using only 32-bit division.
// Avoids both int32 multiplication overflow and 64-bit __divdi3 on 32-bit targets.
inline int32_t mul_div_i32(int32_t a, int32_t b, int32_t den) {
    const int32_t q = a / den;
    const int32_t r = a % den;
    return static_cast<int32_t>(static_cast<int64_t>(q) * b + (r * b) / den);
}

// trunc(d * 65536 / den) for |d| <= 65535, 0 < den < 32768, using only 32-bit division.
inline int64_t fx16_div(int32_t d, int32_t den) {
    return static_cast<int64_t>(d / den) * 65536 + ((d % den) * 65536) / den;
}

inline uint32_t clamp_c255(float f) {
    if (!(f > 0.0f)) return 0u;
    if (f >= 255.0f) return 255u;
    return static_cast<uint32_t>(f);
}

inline uint16_t clamp_z16_f(float z) {
    if (!(z > 0.0f)) return 0u;
    if (z >= 65535.0f) return 65535u;
    return static_cast<uint16_t>(z);
}

inline bool clamp_clip_rect(const SwSurface& dst, const SwRasterState& rs,
                            int32_t& clip_x0, int32_t& clip_y0,
                            int32_t& clip_x1, int32_t& clip_y1) {
    uint64_t x0 = 0u, y0 = 0u;
    uint64_t x1 = dst.width, y1 = dst.height;
    if (x1 > static_cast<uint64_t>(kCoordLimit)) x1 = static_cast<uint64_t>(kCoordLimit);
    if (y1 > static_cast<uint64_t>(kCoordLimit)) y1 = static_cast<uint64_t>(kCoordLimit);
    if (rs.scissor_en) {
        const uint64_t sx0 = rs.sx;
        const uint64_t sy0 = rs.sy;
        const uint64_t sx1 = static_cast<uint64_t>(rs.sx) + static_cast<uint64_t>(rs.sw);
        const uint64_t sy1 = static_cast<uint64_t>(rs.sy) + static_cast<uint64_t>(rs.sh);
        if (sx0 > x0) x0 = sx0;
        if (sy0 > y0) y0 = sy0;
        if (sx1 < x1) x1 = sx1;
        if (sy1 < y1) y1 = sy1;
    }
    if (x0 >= x1 || y0 >= y1) return false;
    clip_x0 = static_cast<int32_t>(x0);
    clip_y0 = static_cast<int32_t>(y0);
    clip_x1 = static_cast<int32_t>(x1);
    clip_y1 = static_cast<int32_t>(y1);
    return true;
}

// Modulate 0x00RRGGBB texel by 0..255 diffuse (dr, dg, db), packing R&B in one multiply
// (from mesa-remeber swrast d8f7b6e).
inline uint32_t modulate_rb_g(uint32_t texel, uint32_t dr, uint32_t dg, uint32_t db) {
    if (dr == dg && dg == db) {
        // Common grayscale lighting (e.g. directional diffuse): 2 multiplies total!
        const uint32_t rb = (((texel & 0x00FF00FFu) * dr) >> 8) & 0x00FF00FFu;
        const uint32_t g  = (((texel & 0x0000FF00u) * dr) >> 8) & 0x0000FF00u;
        return rb | g;
    }
    const uint32_t tr = (texel >> 16) & 0xFFu, tg = (texel >> 8) & 0xFFu, tb = texel & 0xFFu;
    return (((tr * dr) >> 8) << 16) | (((tg * dg) >> 8) << 8) | ((tb * db) >> 8);
}

inline uint32_t extract_alpha(uint32_t argb) {
    const uint32_t a = (argb >> 24) & 0xFFu;
    return (a == 0u) ? 255u : a;
}

inline uint32_t blend_pixel(uint32_t dst_rgb, uint32_t src_rgb, uint32_t a, bool additive, bool multiply, bool mod2x = false) {
    if (multiply) {
        const uint32_t dr = (dst_rgb >> 16) & 0xFFu, dg = (dst_rgb >> 8) & 0xFFu, db = dst_rgb & 0xFFu;
        const uint32_t sr = (src_rgb >> 16) & 0xFFu, sg = (src_rgb >> 8) & 0xFFu, sb = src_rgb & 0xFFu;
        if (mod2x) {
            uint32_t r = (dr * sr) >> 7, g = (dg * sg) >> 7, b = (db * sb) >> 7;
            if (r > 255u) r = 255u;
            if (g > 255u) g = 255u;
            if (b > 255u) b = 255u;
            return (r << 16) | (g << 8) | b;
        }
        return (((dr * sr) >> 8) << 16) | (((dg * sg) >> 8) << 8) | ((db * sb) >> 8);
    }
    if (additive) {
        uint32_t r = ((dst_rgb >> 16) & 0xFFu) + ((src_rgb >> 16) & 0xFFu);
        uint32_t g = ((dst_rgb >> 8)  & 0xFFu) + ((src_rgb >> 8)  & 0xFFu);
        uint32_t b = (dst_rgb & 0xFFu) + (src_rgb & 0xFFu);
        if (r > 255u) r = 255u;
        if (g > 255u) g = 255u;
        if (b > 255u) b = 255u;
        return (r << 16) | (g << 8) | b;
    }
    const uint32_t ia = 255u - a;
    const uint32_t rb = ((((src_rgb & 0x00FF00FFu) * a + (dst_rgb & 0x00FF00FFu) * ia) >> 8) & 0x00FF00FFu);
    const uint32_t g  = ((((src_rgb & 0x0000FF00u) * a + (dst_rgb & 0x0000FF00u) * ia) >> 8) & 0x0000FF00u);
    return rb | g;
}

} // namespace

void sw_clear_color32(const SwSurface& dst, uint32_t rgb) {
    if (!dst.pixels || dst.width == 0u || dst.height == 0u) return;
    const uint32_t px = abi::cpu_to_le32(rgb & 0x00FFFFFFu);
    const uint64_t px64 = static_cast<uint64_t>(px) | (static_cast<uint64_t>(px) << 32);
    for (uint32_t y = 0; y < dst.height; ++y) {
        volatile uint32_t* line = dst.pixels + y * dst.stride;
        uint32_t x = 0u;
        if ((reinterpret_cast<uintptr_t>(line) & 7u) == 0u) {
            auto* line64 = reinterpret_cast<volatile uint64_t*>(line);
            const uint32_t pairs = dst.width >> 1;
            for (uint32_t i = 0; i < pairs; ++i) line64[i] = px64;
            x = pairs << 1;
        }
        for (; x < dst.width; ++x) line[x] = px;
    }
}

void sw_clear_depth16(const SwDepthSurface& zbuf, uint16_t z16) {
    if (!zbuf.depth || zbuf.width == 0u || zbuf.height == 0u) return;
    const uint16_t zv = abi::cpu_to_le16(z16);
    const uint32_t z32 = static_cast<uint32_t>(zv) | (static_cast<uint32_t>(zv) << 16);
    const uint64_t z64 = static_cast<uint64_t>(z32) | (static_cast<uint64_t>(z32) << 32);
    for (uint32_t y = 0; y < zbuf.height; ++y) {
        volatile uint16_t* line = zbuf.depth + y * zbuf.stride;
        uint32_t x = 0u;
        if ((reinterpret_cast<uintptr_t>(line) & 7u) == 0u) {
            auto* line64 = reinterpret_cast<volatile uint64_t*>(line);
            const uint32_t quads = zbuf.width >> 2;
            for (uint32_t i = 0; i < quads; ++i) line64[i] = z64;
            x = quads << 2;
        }
        for (; x < zbuf.width; ++x) line[x] = zv;
    }
}

void sw_draw_gouraud_tri(const SwSurface& dst, const SwDepthSurface* zbuf, bool z_write,
                         int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                         int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                         int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2,
                         const SwRasterState& rs) {
    if (!dst.pixels) return;
    struct Vtx { int32_t x, y, z, r, g, b; };
    auto make_v = [](int32_t x, int32_t y, int32_t z, uint32_t rgb) -> Vtx {
        return Vtx{clamp_coord(x), clamp_coord(y), clamp_z16(z),
                   static_cast<int32_t>((rgb >> 16) & 0xFFu),
                   static_cast<int32_t>((rgb >> 8) & 0xFFu),
                   static_cast<int32_t>(rgb & 0xFFu)};
    };
    const uint32_t alpha = (extract_alpha(rgb0) + extract_alpha(rgb1) + extract_alpha(rgb2)) / 3u;
    Vtx p0 = make_v(x0, y0, z0, rgb0), p1 = make_v(x1, y1, z1, rgb1), p2 = make_v(x2, y2, z2, rgb2);
    auto swap_v = [](Vtx& a, Vtx& b) { Vtx tmp = a; a = b; b = tmp; };
    if (p0.y > p1.y) swap_v(p0, p1);
    if (p1.y > p2.y) swap_v(p1, p2);
    if (p0.y > p1.y) swap_v(p0, p1);
    if (p2.y == p0.y) return;

    const bool use_z = (zbuf && zbuf->depth && zbuf->width >= dst.width && zbuf->height >= dst.height);
    int32_t clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;
    if (!clamp_clip_rect(dst, rs, clip_x0, clip_y0, clip_x1, clip_y1)) return;
    const int32_t y_start = (p0.y < clip_y0) ? clip_y0 : p0.y;
    const int32_t y_end   = (p2.y >= clip_y1) ? (clip_y1 - 1) : p2.y;
    const int32_t dy02 = p2.y - p0.y, dy01 = p1.y - p0.y, dy12 = p2.y - p1.y;

    for (int32_t y = y_start; y <= y_end; ++y) {
        const int32_t t02 = y - p0.y;
        int32_t xA = p0.x + mul_div_i32(p2.x - p0.x, t02, dy02);
        int32_t zA = p0.z + mul_div_i32(p2.z - p0.z, t02, dy02);
        int32_t rA = p0.r + mul_div_i32(p2.r - p0.r, t02, dy02);
        int32_t gA = p0.g + mul_div_i32(p2.g - p0.g, t02, dy02);
        int32_t bA = p0.b + mul_div_i32(p2.b - p0.b, t02, dy02);

        int32_t xB = p1.x, zB = p1.z, rB = p1.r, gB = p1.g, bB = p1.b;
        if (y < p1.y && dy01 > 0) {
            xB = p0.x + mul_div_i32(p1.x - p0.x, t02, dy01);
            zB = p0.z + mul_div_i32(p1.z - p0.z, t02, dy01);
            rB = p0.r + mul_div_i32(p1.r - p0.r, t02, dy01);
            gB = p0.g + mul_div_i32(p1.g - p0.g, t02, dy01);
            bB = p0.b + mul_div_i32(p1.b - p0.b, t02, dy01);
        } else if (dy12 > 0) {
            const int32_t t12 = y - p1.y;
            xB = p1.x + mul_div_i32(p2.x - p1.x, t12, dy12);
            zB = p1.z + mul_div_i32(p2.z - p1.z, t12, dy12);
            rB = p1.r + mul_div_i32(p2.r - p1.r, t12, dy12);
            gB = p1.g + mul_div_i32(p2.g - p1.g, t12, dy12);
            bB = p1.b + mul_div_i32(p2.b - p1.b, t12, dy12);
        }

        if (xA > xB) {
            int32_t tmp;
            tmp = xA; xA = xB; xB = tmp; tmp = zA; zA = zB; zB = tmp;
            tmp = rA; rA = rB; rB = tmp; tmp = gA; gA = gB; gB = tmp;
            tmp = bA; bA = bB; bB = tmp;
        }
        const int32_t dx = xB - xA;
        int32_t xL = xA < clip_x0 ? clip_x0 : xA, xR = xB > clip_x1 ? clip_x1 : xB;
        if (xL >= xR) continue;

        volatile uint32_t* line = dst.pixels + static_cast<uint32_t>(y) * dst.stride;
        volatile uint16_t* zline = use_z ? (zbuf->depth + static_cast<uint32_t>(y) * zbuf->stride) : nullptr;
        const int32_t denom = (dx > 0) ? dx : 1;
        // Step in 16.16 fixed point (zero division in inner pixel loop!).
        const int64_t dz = fx16_div(zB - zA, denom);
        const int64_t dr = fx16_div(rB - rA, denom);
        const int64_t dg = fx16_div(gB - gA, denom);
        const int64_t db = fx16_div(bB - bA, denom);
        const int64_t skip = xL - xA;
        int64_t zc = (static_cast<int64_t>(zA) << 16) + dz * skip;
        int64_t rc = (static_cast<int64_t>(rA) << 16) + dr * skip;
        int64_t gc = (static_cast<int64_t>(gA) << 16) + dg * skip;
        int64_t bc = (static_cast<int64_t>(bA) << 16) + db * skip;

        for (int32_t x = xL; x < xR; ++x) {
            if (zline) {
                const int64_t zi = zc >> 16;
                const uint16_t zu = (zi <= 0) ? 0u : ((zi >= 65535) ? 65535u : static_cast<uint16_t>(zi));
                const uint16_t zb = abi::le16_to_cpu(zline[x]);
                if (rs.depth_leq ? (zu > zb) : (zu >= zb)) {
                    zc += dz; rc += dr; gc += dg; bc += db;
                    continue;
                }
                if (z_write) zline[x] = abi::cpu_to_le16(zu);
            }
            const uint32_t r = static_cast<uint32_t>((rc >> 16) & 0xFF);
            const uint32_t g = static_cast<uint32_t>((gc >> 16) & 0xFF);
            const uint32_t b = static_cast<uint32_t>((bc >> 16) & 0xFF);
            uint32_t out_rgb = (r << 16) | (g << 8) | b;
            if (rs.blend_en) out_rgb = blend_pixel(abi::le32_to_cpu(line[x]), out_rgb, alpha, rs.blend_add, rs.blend_mul);
            line[x] = abi::cpu_to_le32(out_rgb);
            zc += dz; rc += dr; gc += dg; bc += db;
        }
    }
}

void sw_draw_tex_tri(const SwSurface& dst, const SwSurface& tex,
                     const SwDepthSurface* zbuf, bool z_write,
                     int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                     int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                     int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2,
                     const SwRasterState& rs) {
    if (!dst.pixels || !tex.pixels || tex.width == 0u || tex.height == 0u) return;

    const uint32_t alpha = (extract_alpha(rgb0) + extract_alpha(rgb1) + extract_alpha(rgb2)) / 3u;
    const bool white_mod = ((rgb0 & 0x00FFFFFFu) == 0x00FFFFFFu) &&
                           ((rgb1 & 0x00FFFFFFu) == 0x00FFFFFFu) &&
                           ((rgb2 & 0x00FFFFFFu) == 0x00FFFFFFu);

    struct Vtx { int32_t x, y; float z, r, g, b, s, t, q; };
    auto make_v = [](int32_t x, int32_t y, int32_t z16, uint32_t rgb, int32_t u16, int32_t v16, int32_t q16) -> Vtx {
        const float q = (q16 > 0) ? (static_cast<float>(q16) / 65536.0f) : 1.0f;
        return Vtx{
            clamp_coord(x), clamp_coord(y), static_cast<float>(clamp_z16(z16)),
            static_cast<float>((rgb >> 16) & 0xFFu),
            static_cast<float>((rgb >> 8) & 0xFFu),
            static_cast<float>(rgb & 0xFFu),
            (static_cast<float>(u16) / 65536.0f) * q,
            (static_cast<float>(v16) / 65536.0f) * q,
            q,
        };
    };
    Vtx p0 = make_v(x0, y0, z0, rgb0, u0, v0, q0),
        p1 = make_v(x1, y1, z1, rgb1, u1, v1, q1),
        p2 = make_v(x2, y2, z2, rgb2, u2, v2, q2);
    auto swap_v = [](Vtx& a, Vtx& b) { Vtx tmp = a; a = b; b = tmp; };
    if (p0.y > p1.y) swap_v(p0, p1);
    if (p1.y > p2.y) swap_v(p1, p2);
    if (p0.y > p1.y) swap_v(p0, p1);
    if (p2.y == p0.y) return;

    const float dy02 = static_cast<float>(p2.y - p0.y), dy01 = static_cast<float>(p1.y - p0.y);
    const float area = static_cast<float>(p1.x - p0.x) * dy02 - static_cast<float>(p2.x - p0.x) * dy01;
    if (area > -0.5f && area < 0.5f) return;
    const float inv_area = 1.0f / area;

    auto grad_x = [&](float a0, float a1, float a2) -> float {
        return ((a1 - a0) * dy02 - (a2 - a0) * dy01) * inv_area;
    };
    const float dz_dx = grad_x(p0.z, p1.z, p2.z);
    const float dr_dx = grad_x(p0.r, p1.r, p2.r), dg_dx = grad_x(p0.g, p1.g, p2.g), db_dx = grad_x(p0.b, p1.b, p2.b);
    const float ds_dx = grad_x(p0.s, p1.s, p2.s), dt_dx = grad_x(p0.t, p1.t, p2.t), dq_dx = grad_x(p0.q, p1.q, p2.q);

    const bool use_z = (zbuf && zbuf->depth && zbuf->width >= dst.width && zbuf->height >= dst.height);
    int32_t clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;
    if (!clamp_clip_rect(dst, rs, clip_x0, clip_y0, clip_x1, clip_y1)) return;
    const int32_t y_start = (p0.y < clip_y0) ? clip_y0 : p0.y;
    const int32_t y_end   = (p2.y >= clip_y1) ? (clip_y1 - 1) : p2.y;
    const float inv_dy02 = 1.0f / dy02;
    const float inv_dy01 = (p1.y > p0.y) ? (1.0f / dy01) : 0.0f;
    const float inv_dy12 = (p2.y > p1.y) ? (1.0f / static_cast<float>(p2.y - p1.y)) : 0.0f;
    const float twf = static_cast<float>(tex.width) * 65536.0f, thf = static_cast<float>(tex.height) * 65536.0f;
    const uint32_t tw_mask = tex.width - 1u, th_mask = tex.height - 1u;
    const bool pow2 = ((tex.width & tw_mask) == 0u) && ((tex.height & th_mask) == 0u);

    for (int32_t y = y_start; y <= y_end; ++y) {
        const float fA = static_cast<float>(y - p0.y) * inv_dy02;
        int32_t xA = p0.x + static_cast<int32_t>(static_cast<float>(p2.x - p0.x) * fA);
        float zA = p0.z + (p2.z - p0.z) * fA;
        float rA = p0.r + (p2.r - p0.r) * fA, gA = p0.g + (p2.g - p0.g) * fA, bA = p0.b + (p2.b - p0.b) * fA;
        float sA = p0.s + (p2.s - p0.s) * fA, tA = p0.t + (p2.t - p0.t) * fA, qA = p0.q + (p2.q - p0.q) * fA;

        int32_t xB = p1.x;
        float zB = p1.z, rB = p1.r, gB = p1.g, bB = p1.b, sB = p1.s, tB = p1.t, qB = p1.q;
        if (y < p1.y && p1.y > p0.y) {
            const float fB = static_cast<float>(y - p0.y) * inv_dy01;
            xB = p0.x + static_cast<int32_t>(static_cast<float>(p1.x - p0.x) * fB);
            zB = p0.z + (p1.z - p0.z) * fB;
            rB = p0.r + (p1.r - p0.r) * fB; gB = p0.g + (p1.g - p0.g) * fB; bB = p0.b + (p1.b - p0.b) * fB;
            sB = p0.s + (p1.s - p0.s) * fB; tB = p0.t + (p1.t - p0.t) * fB; qB = p0.q + (p1.q - p0.q) * fB;
        } else if (p2.y > p1.y) {
            const float fB = static_cast<float>(y - p1.y) * inv_dy12;
            xB = p1.x + static_cast<int32_t>(static_cast<float>(p2.x - p1.x) * fB);
            zB = p1.z + (p2.z - p1.z) * fB;
            rB = p1.r + (p2.r - p1.r) * fB; gB = p1.g + (p2.g - p1.g) * fB; bB = p1.b + (p2.b - p1.b) * fB;
            sB = p1.s + (p2.s - p1.s) * fB; tB = p1.t + (p2.t - p1.t) * fB; qB = p1.q + (p2.q - p1.q) * fB;
        }

        int32_t xL = xA, xR = xB;
        float zL = zA, rL = rA, gL = gA, bL = bA, sL = sA, tL = tA, qL = qA;
        if (xA > xB) {
            xL = xB; xR = xA; zL = zB; rL = rB; gL = gB; bL = bB; sL = sB; tL = tB; qL = qB;
        }
        if (xL < clip_x0) {
            const float skip = static_cast<float>(clip_x0 - xL);
            zL += skip * dz_dx;
            rL += skip * dr_dx; gL += skip * dg_dx; bL += skip * db_dx;
            sL += skip * ds_dx; tL += skip * dt_dx; qL += skip * dq_dx;
            xL = clip_x0;
        }
        if (xR > clip_x1) xR = clip_x1;
        if (xL >= xR) continue;

        volatile uint32_t* line = dst.pixels + static_cast<uint32_t>(y) * dst.stride;
        volatile uint16_t* zline = use_z ? (zbuf->depth + static_cast<uint32_t>(y) * zbuf->stride) : nullptr;

        // 16-pixel perspective runs (mesa-remeber swrast 64ed3d9):
        // Divide 1/q once per 16-pixel run and step UV in 16.16 fixed point inside the run!
        float inv_q0 = (qL > 1e-6f) ? (1.0f / qL) : 1.0f;
        int32_t u_cur = sw_f2i(sL * inv_q0 * twf);
        int32_t v_cur = sw_f2i(tL * inv_q0 * thf);

        int32_t x = xL;
        while (x < xR) {
            const int32_t run = (xR - x >= 16) ? 16 : (xR - x);
            const float frun = static_cast<float>(run);
            const float s_next = sL + ds_dx * frun, t_next = tL + dt_dx * frun, q_next = qL + dq_dx * frun;
            const float inv_q1 = (q_next > 1e-6f) ? (1.0f / q_next) : 1.0f;
            const int32_t u_next = sw_f2i(s_next * inv_q1 * twf);
            const int32_t v_next = sw_f2i(t_next * inv_q1 * thf);
            const int32_t du = (run == 16) ? ((u_next - u_cur) >> 4) : ((u_next - u_cur) / run);
            const int32_t dv = (run == 16) ? ((v_next - v_cur) >> 4) : ((v_next - v_cur) / run);

            for (int32_t k = 0; k < run; ++k, ++x) {
                // Early depth test BEFORE texel fetch (mesa-remeber swrast 170384d).
                if (zline) {
                    const uint16_t zu = clamp_z16_f(zL);
                    const uint16_t zb = abi::le16_to_cpu(zline[x]);
                    if (rs.depth_leq ? (zu > zb) : (zu >= zb)) {
                        u_cur += du; v_cur += dv;
                        zL += dz_dx; rL += dr_dx; gL += dg_dx; bL += db_dx;
                        continue;
                    }
                    if (z_write && !rs.alpha_test) zline[x] = abi::cpu_to_le16(zu);
                }
                const int32_t iu = u_cur >> 16, iv = v_cur >> 16;
                uint32_t texel;
                if (rs.tex_filter_lin && pow2) {
                    const uint32_t x0 = static_cast<uint32_t>(iu) & tw_mask;
                    const uint32_t y0 = static_cast<uint32_t>(iv) & th_mask;
                    const uint32_t x1 = (x0 + 1u) & tw_mask;
                    const uint32_t y1 = (y0 + 1u) & th_mask;
                    const uint32_t fx = static_cast<uint32_t>((u_cur >> 8) & 0xFF);
                    const uint32_t fy = static_cast<uint32_t>((v_cur >> 8) & 0xFF);
                    const uint32_t ifx = 256u - fx, ify = 256u - fy;
                    const uint32_t c00 = abi::le32_to_cpu(tex.pixels[y0 * tex.stride + x0]);
                    const uint32_t c10 = abi::le32_to_cpu(tex.pixels[y0 * tex.stride + x1]);
                    const uint32_t c01 = abi::le32_to_cpu(tex.pixels[y1 * tex.stride + x0]);
                    const uint32_t c11 = abi::le32_to_cpu(tex.pixels[y1 * tex.stride + x1]);
                    const uint32_t rb0 = (((c00 & 0x00FF00FFu) * ifx + (c10 & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                    const uint32_t rb1 = (((c01 & 0x00FF00FFu) * ifx + (c11 & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                    const uint32_t rb  = ((rb0 * ify + rb1 * fy) >> 8) & 0x00FF00FFu;
                    const uint32_t ag0 = ((((c00 >> 8) & 0x00FF00FFu) * ifx + ((c10 >> 8) & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                    const uint32_t ag1 = ((((c01 >> 8) & 0x00FF00FFu) * ifx + ((c11 >> 8) & 0x00FF00FFu) * fx) >> 8) & 0x00FF00FFu;
                    const uint32_t ag  = ((ag0 * ify + ag1 * fy) & 0xFF00FF00u);
                    texel = rb | ag;
                } else {
                    const uint32_t tx = pow2
                        ? (static_cast<uint32_t>(iu) & tw_mask)
                        : static_cast<uint32_t>(iu < 0 ? 0 : (iu >= static_cast<int32_t>(tex.width) ? static_cast<int32_t>(tex.width - 1u) : iu));
                    const uint32_t ty = pow2
                        ? (static_cast<uint32_t>(iv) & th_mask)
                        : static_cast<uint32_t>(iv < 0 ? 0 : (iv >= static_cast<int32_t>(tex.height) ? static_cast<int32_t>(tex.height - 1u) : iv));
                    texel = abi::le32_to_cpu(tex.pixels[ty * tex.stride + tx]);
                }
                if (rs.alpha_test && (((texel >> 24) & 0xFFu) < 128u)) {
                    u_cur += du; v_cur += dv;
                    zL += dz_dx; rL += dr_dx; gL += dg_dx; bL += db_dx;
                    continue;
                }
                if (zline && z_write && rs.alpha_test) {
                    const uint16_t zu = clamp_z16_f(zL);
                    zline[x] = abi::cpu_to_le16(zu);
                }
                uint32_t out_rgb = white_mod
                    ? (texel & 0x00FFFFFFu)
                    : modulate_rb_g(texel, clamp_c255(rL), clamp_c255(gL), clamp_c255(bL));
                if (rs.blend_en) out_rgb = blend_pixel(abi::le32_to_cpu(line[x]), out_rgb, alpha, rs.blend_add, rs.blend_mul, rs.tex_mod2x);
                line[x] = abi::cpu_to_le32(out_rgb);
                u_cur += du; v_cur += dv;
                zL += dz_dx; rL += dr_dx; gL += dg_dx; bL += db_dx;
            }
            sL = s_next; tL = t_next; qL = q_next;
            u_cur = u_next; v_cur = v_next;
        }
    }
}

} // namespace gpu::core::util
