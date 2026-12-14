// Software 3D triangle rasterizer interface
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/state.h"
#include <stddef.h>
#include <stdint.h>

namespace gpu::core::util {

struct SwSurface {
    volatile uint32_t* pixels = nullptr;
    uint32_t           width = 0u, height = 0u, stride = 0u;
};

struct SwDepthSurface {
    volatile uint16_t* depth = nullptr;
    uint32_t           width = 0u, height = 0u, stride = 0u;
};

struct SwRasterState {
    bool     blend_en       = false;
    bool     blend_add      = false;
    bool     scissor_en     = false;
    uint32_t sx = 0u, sy = 0u, sw = 0u, sh = 0u;
    bool     depth_leq      = false;
    bool     alpha_test     = false;
    bool     blend_mul      = false;
    bool     tex_mod2x      = false;
    bool     tex_filter_lin = false;
};

// Saturating float to int32 conversion; NaN maps to 0 (client vertex data is untrusted).
inline int32_t sw_f2i(float f) {
    if (!(f == f)) return 0;
    if (f >= 2147483520.0f) return 2147483520;
    if (f <= -2147483520.0f) return -2147483520;
    return static_cast<int32_t>(f);
}

// Fast 64-bit aligned color clear (from mesa-remeber swrast f02f120).
void sw_clear_color32(const SwSurface& dst, uint32_t rgb);

// Fast 64-bit aligned 16-bit depth clear (from mesa-remeber swrast f02f120).
void sw_clear_depth16(const SwDepthSurface& zbuf, uint16_t z16);

// Early-Z Gouraud triangle rasterizer with direct framebuffer store.
void sw_draw_gouraud_tri(const SwSurface& dst, const SwDepthSurface* zbuf, bool z_write,
                         int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                         int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                         int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2,
                         const SwRasterState& rs = SwRasterState{});

// Fast perspective-correct textured + Gouraud triangle rasterizer:
// - 16-pixel perspective runs (1/w divided once per 16 pixels, affine inside run)
// - Early depth test before texel fetch
// - Single 32-bit texel load, 2-channel packed multiply, white-modulate -> replace
void sw_draw_tex_tri(const SwSurface& dst, const SwSurface& tex,
                     const SwDepthSurface* zbuf, bool z_write,
                     int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                     int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                     int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2,
                     const SwRasterState& rs = SwRasterState{});

} // namespace gpu::core::util
