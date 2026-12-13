// Framebuffer and DRM command-stream server (/dev/fb0, /dev/drm0)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/cursor.h"
#include "abi/drm.h"
#include "common/ring_client.h"
#include "core/util/sw_rast.h"
#include "drivers/fb_drv.h"

namespace {

uintptr_t shm_va_base() {
#if defined(__mips__)
    return 0x0000001000200000ULL; // SGI IP32 has a 4 MiB user window.
#elif __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001018000000ULL;
#elif defined(__i386__)
    return 0x18000000U;
#else
    return 0x10120000U;
#endif
}

#if (__SIZEOF_POINTER__ == 8 && !defined(__sparc__) && !defined(__mips__)) || defined(__i386__)
constexpr size_t kFbShmMaxBytes = 65536u;
constexpr uintptr_t kFbShmStride = 65536u;
#else
constexpr size_t kFbShmMaxBytes = 4096u;
constexpr uintptr_t kFbShmStride = usr::kShmStride;
#endif

constexpr size_t kMaxMappedShm = 64;
uintptr_t g_shm_va[kMaxMappedShm];

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (g_shm_va[shm_id] == 0) {
        const uintptr_t va = shm_va_base() + static_cast<uintptr_t>(shm_id) * kFbShmStride;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, kFbShmMaxBytes, 0, 200)) != 0) {
            return nullptr;
        }
        g_shm_va[shm_id] = va;
    }
    return reinterpret_cast<char*>(g_shm_va[shm_id]);
}

bool starts_with(const char* s, size_t len, const char* pre) {
    size_t i = 0;
    while (pre[i] != '\0') {
        if (i >= len || s[i] != pre[i]) return false;
        ++i;
    }
    return true;
}

uint32_t parse_dec(const char* s, size_t len, size_t* pos) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    uint32_t v = 0;
    while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') {
        v = v * 10u + static_cast<uint32_t>(s[*pos] - '0');
        ++(*pos);
    }
    return v;
}

uint32_t parse_hex32(const char* s, size_t len, size_t* pos) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    if (*pos + 1 < len && s[*pos] == '0' && (s[*pos + 1] == 'x' || s[*pos + 1] == 'X')) *pos += 2;
    uint32_t v = 0;
    while (*pos < len) {
        const char c = s[*pos];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else break;
        v = (v << 4) | d;
        ++(*pos);
    }
    return v;
}

void fb_fill_rect(fb::FbDev* dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    if (!dev || !dev->pixels) return;
    if (x >= dev->width || y >= dev->height) return;
    if (w > dev->width - x) w = dev->width - x;
    if (h > dev->height - y) h = dev->height - y;
    const uint32_t stride = (dev->pitch >= dev->width * 4u) ? (dev->pitch / 4u) : dev->width;
    if (dev->hw_fill_rect && dev->hw_fill_rect(dev, 0u, stride, x, y, w, h, rgb)) return;
    if (x == 0u && y == 0u && w == dev->width && h == dev->height) {
        gpu::core::util::sw_clear_color32({dev->pixels, dev->width, dev->height, stride}, rgb);
        return;
    }
    const uint32_t px = abi::cpu_to_le32(rgb & 0x00FFFFFFu);
    for (uint32_t row = y; row < y + h; ++row) {
        volatile uint32_t* line = dev->pixels + row * stride;
        for (uint32_t col = x; col < x + w; ++col) {
            line[col] = px;
        }
    }
}

void fb_scroll_up(fb::FbDev* dev, uint32_t dy, uint32_t rgb) {
    if (!dev || !dev->pixels || dy == 0) return;
    if (dy >= dev->height) {
        fb_fill_rect(dev, 0, 0, dev->width, dev->height, rgb);
        return;
    }
    const uint32_t stride = (dev->pitch >= dev->width * 4u) ? (dev->pitch / 4u) : dev->width;
    if (dev->hw_blit_2d &&
        dev->hw_blit_2d(dev, 0u, 0u, stride, 0u, 0u, 0u, dy, dev->width, dev->height - dy)) {
        fb_fill_rect(dev, 0, dev->height - dy, dev->width, dy, rgb);
        return;
    }
    for (uint32_t row = 0; row + dy < dev->height; ++row) {
        volatile uint32_t* dst = dev->pixels + row * stride;
        const volatile uint32_t* src = dev->pixels + (row + dy) * stride;
        for (uint32_t col = 0; col < dev->width; ++col) {
            dst[col] = src[col];
        }
    }
    fb_fill_rect(dev, 0, dev->height - dy, dev->width, dy, rgb);
}

// --- DRM / GEM / KMS / 2D-3D Command Stream Engine ---

struct GemBo {
    bool      used     = false;
    uint32_t  handle   = 0;
    uint32_t  owner_pid = 0;
    uint32_t  flags    = 0;
    uint32_t  width    = 0;
    uint32_t  height   = 0;
    uint32_t  pitch    = 0;
    uint32_t  bpp      = 32;
    uint32_t  size     = 0;
    uint32_t  shm_id   = 0;
    uint32_t  vram_off = 0;
    uint8_t   tex_fmt  = 0; // 0=ARGB8888, 1=RGB565, 2=ARGB4444, 3=ARGB1555
    uint8_t   mip_levels = 1;
    uint32_t  mip_off[4]{}; // VRAM offsets for mip levels 1..4
    bool      is_kmap  = false;
    volatile uint32_t* pixels = nullptr;
};

constexpr size_t kMaxGemBos = 512;
constexpr size_t kTexSlabBytes = 64u * 1024u * 1024u;
uintptr_t g_tex_slab_va = 0;
size_t    g_tex_slab_off = 0;
constexpr size_t kMaxDrmClients = 8;

struct DrmClientCtx {
    bool         used = false;
    uint32_t     client_pid = 0u, zbuf_handle = 0u, state_flags = 0u;
    uint32_t     sc_x = 0u, sc_y = 0u, sc_w = 0u, sc_h = 0u;
    uint32_t     alpha_func = 4u;
    uint8_t      alpha_ref = 16u;
    bool         fog_enabled = false;
    uint32_t     fog_rgb = 0u;
    uint32_t     stencil_func = 7u, stencil_sfail = 0u, stencil_zfail = 0u, stencil_zpass = 0u;
    uint8_t      stencil_ref = 0u, stencil_mask = 0xFFu, stencil_writemask = 0xFFu;
    bool         z_is_24s8 = false;
    abi::DrmResp last_resp{};
};

GemBo        g_gem_bos[kMaxGemBos];
DrmClientCtx g_drm_clients[kMaxDrmClients];
uint32_t     g_next_gem_handle = 1u, g_active_crtc_handle = abi::kDrmHandleScanout,
             g_drm_fence_seq = 0u, g_vram_next_off = 0u, g_last_3d_pid = 0u;

bool bo_accessible(const GemBo& bo, uint32_t pid) {
    return bo.owner_pid == 0u || bo.owner_pid == pid;
}

DrmClientCtx& get_drm_client(uint32_t pid) {
    for (size_t i = 0; i < kMaxDrmClients; ++i) {
        if (g_drm_clients[i].used && g_drm_clients[i].client_pid == pid) return g_drm_clients[i];
    }
    for (size_t i = 0; i < kMaxDrmClients; ++i) {
        if (!g_drm_clients[i].used) {
            g_drm_clients[i] = DrmClientCtx{};
            g_drm_clients[i].used = true;
            g_drm_clients[i].client_pid = pid;
            return g_drm_clients[i];
        }
    }
    g_drm_clients[0] = DrmClientCtx{};
    g_drm_clients[0].used = true;
    g_drm_clients[0].client_pid = pid;
    return g_drm_clients[0];
}

struct SurfaceView {
    volatile uint32_t* pixels = nullptr;
    uint32_t width    = 0;
    uint32_t height   = 0;
    uint32_t stride   = 0; // pixels per row
    uint32_t bpp      = 32;
    uint32_t vram_off = 0;
    uint8_t  tex_fmt  = 0;
    uint8_t  mip_levels = 1;
    uint32_t mip_off[4]{};
    bool     is_vram  = false;
};

bool resolve_surface(fb::FbDev* dev, uint32_t handle, SurfaceView* out, uint32_t client_pid,
                     bool* out_perm_denied = nullptr) {
    if (out_perm_denied) *out_perm_denied = false;
    if (!dev || !dev->pixels) return false;
    if (handle == abi::kDrmHandleScanout) {
        out->pixels   = dev->pixels;
        out->width    = dev->width;
        out->height   = dev->height;
        out->stride   = (dev->pitch >= dev->width * 4u) ? (dev->pitch / 4u) : dev->width;
        out->bpp      = 32u;
        out->vram_off = 0u;
        out->tex_fmt  = 0u;
        out->mip_levels = 1u;
        for (int k = 0; k < 4; ++k) out->mip_off[k] = 0u;
        out->is_vram  = dev->hw_present;
        return true;
    }
    for (size_t i = 0; i < kMaxGemBos; ++i) {
        if (g_gem_bos[i].used && g_gem_bos[i].handle == handle && g_gem_bos[i].pixels) {
            if (!bo_accessible(g_gem_bos[i], client_pid)) {
                if (out_perm_denied) *out_perm_denied = true;
                return false;
            }
            const uint32_t bps = (g_gem_bos[i].bpp >= 8u) ? (g_gem_bos[i].bpp / 8u) : 4u;
            out->pixels   = g_gem_bos[i].pixels;
            out->width    = g_gem_bos[i].width;
            out->height   = g_gem_bos[i].height;
            out->stride   = (g_gem_bos[i].pitch >= g_gem_bos[i].width * bps)
                                ? (g_gem_bos[i].pitch / bps) : g_gem_bos[i].width;
            out->bpp      = g_gem_bos[i].bpp;
            out->vram_off = g_gem_bos[i].vram_off;
            out->tex_fmt  = g_gem_bos[i].tex_fmt;
            out->mip_levels = g_gem_bos[i].mip_levels;
            for (int k = 0; k < 4; ++k) out->mip_off[k] = g_gem_bos[i].mip_off[k];
            out->is_vram  = ((g_gem_bos[i].flags & (abi::kGemFlagVram | abi::kGemFlagScanout)) != 0u) && dev->hw_present;
            return true;
        }
    }
    return false;
}

void surf_fill_rect(fb::FbDev* dev, const SurfaceView& s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    if (!s.pixels || s.bpp != 32u || x >= s.width || y >= s.height) return;
    if (w > s.width - x) w = s.width - x;
    if (h > s.height - y) h = s.height - y;
    if (s.is_vram && dev->hw_fill_rect &&
        dev->hw_fill_rect(dev, s.vram_off, s.stride, x, y, w, h, rgb)) {
        return;
    }
    if (x == 0u && y == 0u && w == s.width && h == s.height) {
        gpu::core::util::sw_clear_color32({s.pixels, s.width, s.height, s.stride}, rgb);
        return;
    }
    const uint32_t px = abi::cpu_to_le32(rgb & 0x00FFFFFFu);
    for (uint32_t row = y; row < y + h; ++row) {
        volatile uint32_t* line = s.pixels + row * s.stride;
        for (uint32_t col = x; col < x + w; ++col) {
            line[col] = px;
        }
    }
}

void surf_blit_2d(fb::FbDev* dev, const SurfaceView& dst, const SurfaceView& src,
                  uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    if (!dst.pixels || !src.pixels || dst.bpp != 32u || src.bpp != 32u) return;
    if (dx >= dst.width || dy >= dst.height || sx >= src.width || sy >= src.height) return;
    if (w > dst.width - dx)  w = dst.width - dx;
    if (w > src.width - sx)  w = src.width - sx;
    if (h > dst.height - dy) h = dst.height - dy;
    if (h > src.height - sy) h = src.height - sy;
    if (dst.is_vram && src.is_vram && dst.stride == src.stride && dev->hw_blit_2d &&
        dev->hw_blit_2d(dev, dst.vram_off, src.vram_off, dst.stride, dx, dy, sx, sy, w, h)) {
        return;
    }
    for (uint32_t row = 0; row < h; ++row) {
        volatile uint32_t* dline = dst.pixels + (dy + row) * dst.stride + dx;
        const volatile uint32_t* sline = src.pixels + (sy + row) * src.stride + sx;
        uint32_t col = 0u;
        if (((reinterpret_cast<uintptr_t>(dline) | reinterpret_cast<uintptr_t>(sline)) & 7u) == 0u) {
            auto* d64 = reinterpret_cast<volatile uint64_t*>(dline);
            const auto* s64 = reinterpret_cast<const volatile uint64_t*>(sline);
            const uint32_t pairs = w >> 1;
            for (uint32_t i = 0; i < pairs; ++i) d64[i] = s64[i];
            col = pairs << 1;
        }
        for (; col < w; ++col) {
            dline[col] = sline[col];
        }
    }
}

void surf_blit_mono1bpp(fb::FbDev* dev, const SurfaceView& s,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        uint32_t fg_rgb, uint32_t bg_rgb,
                        const uint8_t* bits, size_t bits_len) {
    if (!s.pixels || s.bpp != 32u || !bits || w == 0 || h == 0 || (w & 7u) != 0u) return;
    if (x > s.width || w > s.width - x || y > s.height || h > s.height - y) return;
    const size_t row_bytes = w / 8u;
    if (static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(h) > bits_len) return;
    if (s.is_vram && dev->hw_blit_mono1bpp &&
        dev->hw_blit_mono1bpp(dev, s.vram_off, s.stride, x, y, w, h, fg_rgb, bg_rgb, bits, bits_len)) {
        return;
    }
    const uint32_t fg = abi::cpu_to_le32(fg_rgb & 0x00FFFFFFu);
    const uint32_t bg = abi::cpu_to_le32(bg_rgb & 0x00FFFFFFu);
    for (uint32_t r = 0; r < h; ++r) {
        volatile uint32_t* dst = s.pixels + (y + r) * s.stride + x;
        const uint8_t* src_row = bits + r * row_bytes;
        for (size_t bx = 0; bx < row_bytes; ++bx) {
            const uint8_t m = src_row[bx];
            volatile uint32_t* p = dst + bx * 8u;
            p[0] = (m & 0x80u) ? fg : bg;
            p[1] = (m & 0x40u) ? fg : bg;
            p[2] = (m & 0x20u) ? fg : bg;
            p[3] = (m & 0x10u) ? fg : bg;
            p[4] = (m & 0x08u) ? fg : bg;
            p[5] = (m & 0x04u) ? fg : bg;
            p[6] = (m & 0x02u) ? fg : bg;
            p[7] = (m & 0x01u) ? fg : bg;
        }
    }
}

void surf_clear_z16(fb::FbDev* dev, const SurfaceView& zbuf, uint16_t z16) {
    if (!zbuf.pixels || zbuf.bpp != 16u || zbuf.width == 0 || zbuf.height == 0) return;
    if (zbuf.is_vram && dev && dev->hw_clear_z16 &&
        dev->hw_clear_z16(dev, zbuf.vram_off, zbuf.stride, zbuf.width, zbuf.height, z16)) {
        return;
    }
    gpu::core::util::sw_clear_depth16(
        {reinterpret_cast<volatile uint16_t*>(zbuf.pixels), zbuf.width, zbuf.height, zbuf.stride}, z16);
}

void surf_draw_gouraud_tri(fb::FbDev* dev, const SurfaceView& s, const SurfaceView* zbuf, bool z_write,
                           int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                           int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                           int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2,
                           const gpu::core::util::SwRasterState& rs) {
    if (!s.pixels || s.bpp != 32u) return;
    const bool has_z = (zbuf && zbuf->pixels &&
                        (zbuf->bpp == 16u || zbuf->bpp == 32u) &&
                        zbuf->width == s.width && zbuf->height == s.height);
    if (s.is_vram && (!has_z || zbuf->is_vram) && dev->hw_draw_gouraud_tri &&
        dev->hw_draw_gouraud_tri(dev, s.vram_off, s.stride,
                                 has_z ? zbuf->vram_off : 0xFFFFFFFFu, z_write,
                                 x0, y0, z0, rgb0, x1, y1, z1, rgb1, x2, y2, z2, rgb2)) {
        return;
    }
    if (s.is_vram && dev && dev->hw_wait_idle) dev->hw_wait_idle(dev);
    const bool use_sw_z = has_z && zbuf->bpp == 16u;
    const gpu::core::util::SwDepthSurface sw_z = use_sw_z
        ? gpu::core::util::SwDepthSurface{reinterpret_cast<volatile uint16_t*>(zbuf->pixels), zbuf->width, zbuf->height, zbuf->stride}
        : gpu::core::util::SwDepthSurface{};
    gpu::core::util::sw_draw_gouraud_tri(
        {s.pixels, s.width, s.height, s.stride}, use_sw_z ? &sw_z : nullptr, z_write,
        x0, y0, z0, rgb0, x1, y1, z1, rgb1, x2, y2, z2, rgb2, rs);
}

void surf_draw_tex_tri(fb::FbDev* dev, const SurfaceView& dst, const SurfaceView& tex, const SurfaceView* zbuf, bool z_write,
                       int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                       int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                       int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2,
                       const gpu::core::util::SwRasterState& rs) {
    if (!dst.pixels || dst.bpp != 32u || !tex.pixels || tex.width == 0 || tex.height == 0) return;
    const bool has_z = (zbuf && zbuf->pixels &&
                        (zbuf->bpp == 16u || zbuf->bpp == 32u) &&
                        zbuf->width == dst.width && zbuf->height == dst.height);
    if (dst.is_vram && tex.is_vram && (!has_z || zbuf->is_vram) && dev && dev->hw_draw_tex_tri) {
        if (dev->hw_draw_tex_tri(dev, dst.vram_off, dst.stride,
                                 has_z ? zbuf->vram_off : 0xFFFFFFFFu, z_write,
                                 tex.vram_off, tex.width, tex.height,
                                 x0, y0, z0, rgb0, u0, v0, q0,
                                 x1, y1, z1, rgb1, u1, v1, q1,
                                 x2, y2, z2, rgb2, u2, v2, q2)) {
            return;
        }
    }
    if (tex.bpp != 32u) return;
    if (dst.is_vram && dev && dev->hw_wait_idle) dev->hw_wait_idle(dev);
    const bool use_sw_z = has_z && zbuf->bpp == 16u;
    const gpu::core::util::SwDepthSurface sw_z = use_sw_z
        ? gpu::core::util::SwDepthSurface{reinterpret_cast<volatile uint16_t*>(zbuf->pixels), zbuf->width, zbuf->height, zbuf->stride}
        : gpu::core::util::SwDepthSurface{};
    gpu::core::util::sw_draw_tex_tri(
        {dst.pixels, dst.width, dst.height, dst.stride},
        {tex.pixels, tex.width, tex.height, tex.stride},
        use_sw_z ? &sw_z : nullptr, z_write,
        x0, y0, z0, rgb0, u0, v0, q0, x1, y1, z1, rgb1, u1, v1, q1, x2, y2, z2, rgb2, u2, v2, q2, rs);
}

gpu::core::util::SwRasterState make_sw_rs(const DrmClientCtx& cctx) {
    return gpu::core::util::SwRasterState{
        (cctx.state_flags & abi::k3dStateBlend) != 0u,
        (cctx.state_flags & abi::k3dStateBlendAdd) != 0u,
        (cctx.state_flags & abi::k3dStateScissor) != 0u,
        cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h,
        (cctx.state_flags & abi::k3dStateDepthLeq) != 0u,
        (cctx.state_flags & abi::k3dStateAlphaTest) != 0u,
        (cctx.state_flags & abi::k3dStateBlendMul) != 0u,
        (cctx.state_flags & abi::k3dStateTexMod2x) != 0u,
        (cctx.state_flags & abi::k3dStateTexFilterLin) != 0u};
}

gpu::core::util::SwRasterState make_sw_rs_tex1(const gpu::core::util::SwRasterState& base, uint32_t tex1_fl) {
    gpu::core::util::SwRasterState rs1 = base;
    rs1.depth_leq = true;
    rs1.blend_en = true;
    rs1.blend_add = (tex1_fl & abi::kDualTex1Add) != 0u;
    rs1.blend_mul = ((tex1_fl & (abi::kDualTex1Add | abi::kDualTex1Decal)) == 0u);
    rs1.tex_mod2x = (tex1_fl & abi::kDualTex1Mod2x) != 0u;
    rs1.tex_filter_lin = (tex1_fl & abi::kDualTex1FilterLin) != 0u;
    rs1.alpha_test = false;
    return rs1;
}

int32_t warp_z_to_z16(float z) {
    if (z <= 0.0f) return 0;
    if (z >= 1.0f) return 65535;
    return static_cast<int32_t>(z * 65535.0f + 0.5f);
}

int32_t warp_rhw_to_q16(float rhw) {
    const float scaled = rhw * 65536.0f;
    if (scaled < 1.0f) return 1;
    if (scaled > 1073741824.0f) return 1073741824;
    return static_cast<int32_t>(scaled + 0.5f);
}

int32_t warp_uv_to_16(float uv) {
    const float scaled = uv * 65536.0f;
    if (scaled < -1073741824.0f) return -1073741824;
    if (scaled > 1073741824.0f) return 1073741824;
    return static_cast<int32_t>(scaled);
}

int32_t exec_drm_cs(fb::FbDev* dev, DrmClientCtx& cctx, const uint8_t* cs, size_t cs_bytes) {
    if (!dev || !cs || cs_bytes < 4u) return abi::kErrInval;
    if (cctx.client_pid != g_last_3d_pid) {
        if (dev->hw_set_3d_state) {
            dev->hw_set_3d_state(dev, cctx.state_flags, cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h);
        }
        if (dev->hw_set_alpha_func) {
            dev->hw_set_alpha_func(dev, cctx.alpha_func, cctx.alpha_ref);
        }
        if (dev->hw_set_fog) {
            dev->hw_set_fog(dev, cctx.fog_enabled, cctx.fog_rgb);
        }
        if (dev->hw_set_stencil) {
            dev->hw_set_stencil(dev, cctx.stencil_func, cctx.stencil_ref, cctx.stencil_mask,
                                cctx.stencil_writemask, cctx.stencil_sfail, cctx.stencil_zfail,
                                cctx.stencil_zpass);
        }
        if (dev->hw_set_z_format) {
            dev->hw_set_z_format(dev, cctx.z_is_24s8);
        }
        g_last_3d_pid = cctx.client_pid;
    }
    size_t off = 0;
    while (off + 4u <= cs_bytes) {
        const uint32_t hdr = abi::rd_le32(cs + off);
        const abi::GpuCmdOp op = abi::gpu_cmd_op(hdr);
        const uint16_t words = abi::gpu_cmd_words(hdr);
        if (words == 0 || off + static_cast<size_t>(words) * 4u > cs_bytes) {
            return abi::kErrInval;
        }
        auto arg = [&](uint16_t idx) -> uint32_t {
            return abi::rd_le32(cs + off + static_cast<size_t>(idx) * 4u);
        };
        if (op == abi::GpuCmdOp::kNop) {
            // No-op
        } else if (op == abi::GpuCmdOp::kFillRect && words >= 7u) {
            SurfaceView dst{};
            if (resolve_surface(dev, arg(1), &dst, cctx.client_pid)) {
                surf_fill_rect(dev, dst, arg(2), arg(3), arg(4), arg(5), arg(6));
            }
        } else if (op == abi::GpuCmdOp::kBlit2d && words >= 9u) {
            SurfaceView dst{}, src{};
            if (resolve_surface(dev, arg(1), &dst, cctx.client_pid) && resolve_surface(dev, arg(2), &src, cctx.client_pid)) {
                surf_blit_2d(dev, dst, src, arg(3), arg(4), arg(5), arg(6), arg(7), arg(8));
            }
        } else if (op == abi::GpuCmdOp::kBlitMono1bpp && words >= 8u) {
            SurfaceView dst{};
            const size_t bits_off = off + 8u * 4u;
            const size_t bits_len = static_cast<size_t>(words - 8u) * 4u;
            if (resolve_surface(dev, arg(1), &dst, cctx.client_pid)) {
                surf_blit_mono1bpp(dev, dst, arg(2), arg(3), arg(4), arg(5),
                                   arg(6), arg(7), cs + bits_off, bits_len);
            }
        } else if (op == abi::GpuCmdOp::kPresent && words >= 6u) {
            SurfaceView dst{}, src{};
            if (resolve_surface(dev, abi::kDrmHandleScanout, &dst, cctx.client_pid) &&
                resolve_surface(dev, arg(1), &src, cctx.client_pid)) {
                const bool vsync = (words >= 7u) ? ((arg(6) & abi::kPageFlipFlagVsync) != 0u) : true;
                if (src.is_vram && dev->hw_set_scanout) {
                    dev->hw_set_scanout(dev, src.vram_off, vsync);
                } else if (src.pixels != dst.pixels) {
                    const uint32_t w = arg(4) ? arg(4) : src.width;
                    const uint32_t h = arg(5) ? arg(5) : src.height;
                    surf_blit_2d(dev, dst, src, arg(2), arg(3), arg(2), arg(3), w, h);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dClear && words >= 3u) {
            SurfaceView dst{};
            if (resolve_surface(dev, arg(1), &dst, cctx.client_pid)) {
                surf_fill_rect(dev, dst, 0u, 0u, dst.width, dst.height, arg(2));
            }
        } else if (op == abi::GpuCmdOp::k3dSetState && words >= 3u) {
            cctx.zbuf_handle = arg(1);
            cctx.state_flags = arg(2);
            if (cctx.zbuf_handle != 0u) {
                SurfaceView zb{};
                if (resolve_surface(dev, cctx.zbuf_handle, &zb, cctx.client_pid)) {
                    cctx.z_is_24s8 = (zb.bpp == 32u);
                    if (dev->hw_set_z_format) {
                        dev->hw_set_z_format(dev, cctx.z_is_24s8);
                    }
                }
            }
            if (dev->hw_set_3d_state) {
                dev->hw_set_3d_state(dev, cctx.state_flags, cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h);
            }
        } else if (op == abi::GpuCmdOp::k3dSetScissor && words >= 5u) {
            cctx.sc_x = arg(1);
            cctx.sc_y = arg(2);
            cctx.sc_w = arg(3);
            cctx.sc_h = arg(4);
            if (dev->hw_set_3d_state) {
                dev->hw_set_3d_state(dev, cctx.state_flags, cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h);
            }
        } else if (op == abi::GpuCmdOp::k3dCreateShader && words >= 4u) {
            const uint32_t sid = arg(1), stage = arg(2), tlen = arg(3);
            if (tlen > 0u && tlen <= (static_cast<size_t>(words) - 4u) * 4u && dev->hw_create_shader) {
                dev->hw_create_shader(dev, sid, stage, reinterpret_cast<const char*>(cs + off + 16u), tlen);
            }
        } else if (op == abi::GpuCmdOp::k3dBindShader && words >= 3u) {
            if (dev->hw_bind_shader) {
                dev->hw_bind_shader(dev, arg(1), arg(2));
            }
        } else if (op == abi::GpuCmdOp::k3dClearDepth && words >= 3u) {
            SurfaceView zbuf{};
            if (resolve_surface(dev, arg(1), &zbuf, cctx.client_pid)) {
                surf_clear_z16(dev, zbuf, static_cast<uint16_t>(arg(2) & 0xFFFFu));
            }
        } else if (op == abi::GpuCmdOp::k3dDrawTris && words >= 3u) {
            SurfaceView dst{};
            const uint32_t tri_cnt = arg(2);
            const gpu::core::util::SwRasterState rs{
                (cctx.state_flags & abi::k3dStateBlend) != 0u,
                (cctx.state_flags & abi::k3dStateBlendAdd) != 0u,
                (cctx.state_flags & abi::k3dStateScissor) != 0u,
                cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h,
                (cctx.state_flags & abi::k3dStateDepthLeq) != 0u,
                (cctx.state_flags & abi::k3dStateAlphaTest) != 0u,
                (cctx.state_flags & abi::k3dStateBlendMul) != 0u,
                (cctx.state_flags & abi::k3dStateTexMod2x) != 0u,
                (cctx.state_flags & abi::k3dStateTexFilterLin) != 0u};
            if (static_cast<uint64_t>(tri_cnt) * 9u <= static_cast<uint64_t>(words - 3u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u) {
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const uint16_t b = static_cast<uint16_t>(3u + ti * 9u);
                    surf_draw_gouraud_tri(dev, dst, nullptr, false,
                                          static_cast<int32_t>(arg(b + 0)), static_cast<int32_t>(arg(b + 1)), 0, arg(b + 2),
                                          static_cast<int32_t>(arg(b + 3)), static_cast<int32_t>(arg(b + 4)), 0, arg(b + 5),
                                          static_cast<int32_t>(arg(b + 6)), static_cast<int32_t>(arg(b + 7)), 0, arg(b + 8), rs);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawTrisZ && words >= 3u) {
            SurfaceView dst{}, zbuf{};
            const uint32_t tri_cnt = arg(2);
            const bool want_z = ((cctx.state_flags & (abi::k3dStateDepthTest | abi::k3dStateStencilTest)) != 0u) &&
                                cctx.zbuf_handle != 0u && resolve_surface(dev, cctx.zbuf_handle, &zbuf, cctx.client_pid);
            const bool z_write = (cctx.state_flags & abi::k3dStateDepthWrite) != 0u;
            const gpu::core::util::SwRasterState rs{
                (cctx.state_flags & abi::k3dStateBlend) != 0u,
                (cctx.state_flags & abi::k3dStateBlendAdd) != 0u,
                (cctx.state_flags & abi::k3dStateScissor) != 0u,
                cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h,
                (cctx.state_flags & abi::k3dStateDepthLeq) != 0u,
                (cctx.state_flags & abi::k3dStateAlphaTest) != 0u,
                (cctx.state_flags & abi::k3dStateBlendMul) != 0u,
                (cctx.state_flags & abi::k3dStateTexMod2x) != 0u,
                (cctx.state_flags & abi::k3dStateTexFilterLin) != 0u};
            if (static_cast<uint64_t>(tri_cnt) * 12u <= static_cast<uint64_t>(words - 3u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u) {
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const uint16_t b = static_cast<uint16_t>(3u + ti * 12u);
                    surf_draw_gouraud_tri(dev, dst, want_z ? &zbuf : nullptr, z_write,
                                          static_cast<int32_t>(arg(b + 0)), static_cast<int32_t>(arg(b + 1)), static_cast<int32_t>(arg(b + 2)),  arg(b + 3),
                                          static_cast<int32_t>(arg(b + 4)), static_cast<int32_t>(arg(b + 5)), static_cast<int32_t>(arg(b + 6)),  arg(b + 7),
                                          static_cast<int32_t>(arg(b + 8)), static_cast<int32_t>(arg(b + 9)), static_cast<int32_t>(arg(b + 10)), arg(b + 11), rs);
                }
            }
        } else if (op == abi::GpuCmdOp::kTexUpload && words >= 6u) {
            SurfaceView tex{};
            const uint32_t x = arg(2), y = arg(3), w = arg(4), h = arg(5);
            if (w > 0 && h > 0 && static_cast<uint64_t>(w) * static_cast<uint64_t>(h) <= static_cast<uint64_t>(words - 6u) &&
                resolve_surface(dev, arg(1), &tex, cctx.client_pid) && tex.pixels && tex.bpp == 32u &&
                x <= tex.width && w <= tex.width - x && y <= tex.height && h <= tex.height - y) {
                if (tex.is_vram && dev->hw_upload_tex) {
                    uint32_t tmp[512];
                    const uint32_t tw = (w <= 512u) ? w : 512u;
                    const uint32_t srows = (tw > 0u) ? (512u / tw) : 1u;
                    bool hw_ok = true;
                    for (uint32_t sy = 0u; sy < h && hw_ok; sy += srows) {
                        const uint32_t rh = (sy + srows <= h) ? srows : (h - sy);
                        for (uint32_t sx = 0u; sx < w && hw_ok; sx += tw) {
                            const uint32_t rw = (sx + tw <= w) ? tw : (w - sx);
                            for (uint32_t rr = 0u; rr < rh; ++rr) {
                                for (uint32_t rc = 0u; rc < rw; ++rc) {
                                    tmp[rr * rw + rc] = arg(static_cast<uint16_t>(6u + (sy + rr) * w + (sx + rc)));
                                }
                            }
                            if (!dev->hw_upload_tex(dev, tex.vram_off, tex.width, tex.height,
                                                    x + sx, y + sy, rw, rh, tmp)) {
                                hw_ok = false;
                            }
                        }
                    }
                    if (hw_ok) {
                        off += static_cast<size_t>(words) * 4u;
                        continue;
                    }
                }
                if (tex.is_vram && dev->hw_wait_idle) dev->hw_wait_idle(dev);
                for (uint32_t row = 0; row < h; ++row) {
                    volatile uint32_t* dst_row = tex.pixels + (y + row) * tex.stride + x;
                    for (uint32_t col = 0; col < w; ++col) {
                        const uint32_t px = arg(static_cast<uint16_t>(6u + row * w + col));
                        dst_row[col] = abi::cpu_to_le32(px);
                    }
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawTexTris && words >= 4u) {
            SurfaceView dst{}, tex{};
            const uint32_t tri_cnt = arg(3);
            const gpu::core::util::SwRasterState rs{
                (cctx.state_flags & abi::k3dStateBlend) != 0u,
                (cctx.state_flags & abi::k3dStateBlendAdd) != 0u,
                (cctx.state_flags & abi::k3dStateScissor) != 0u,
                cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h,
                (cctx.state_flags & abi::k3dStateDepthLeq) != 0u,
                (cctx.state_flags & abi::k3dStateAlphaTest) != 0u,
                (cctx.state_flags & abi::k3dStateBlendMul) != 0u,
                (cctx.state_flags & abi::k3dStateTexMod2x) != 0u,
                (cctx.state_flags & abi::k3dStateTexFilterLin) != 0u};
            if (static_cast<uint64_t>(tri_cnt) * 18u <= static_cast<uint64_t>(words - 4u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u &&
                resolve_surface(dev, arg(2), &tex, cctx.client_pid)) {
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const uint16_t b = static_cast<uint16_t>(4u + ti * 18u);
                    surf_draw_tex_tri(dev, dst, tex, nullptr, false,
                                      static_cast<int32_t>(arg(b + 0)),  static_cast<int32_t>(arg(b + 1)),  0, arg(b + 2),
                                      static_cast<int32_t>(arg(b + 3)),  static_cast<int32_t>(arg(b + 4)),  static_cast<int32_t>(arg(b + 5)),
                                      static_cast<int32_t>(arg(b + 6)),  static_cast<int32_t>(arg(b + 7)),  0, arg(b + 8),
                                      static_cast<int32_t>(arg(b + 9)),  static_cast<int32_t>(arg(b + 10)), static_cast<int32_t>(arg(b + 11)),
                                      static_cast<int32_t>(arg(b + 12)), static_cast<int32_t>(arg(b + 13)), 0, arg(b + 14),
                                      static_cast<int32_t>(arg(b + 15)), static_cast<int32_t>(arg(b + 16)), static_cast<int32_t>(arg(b + 17)), rs);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawTexTrisZ && words >= 4u) {
            SurfaceView dst{}, tex{}, zbuf{};
            const uint32_t tri_cnt = arg(3);
            const bool want_z = ((cctx.state_flags & (abi::k3dStateDepthTest | abi::k3dStateStencilTest)) != 0u) &&
                                cctx.zbuf_handle != 0u && resolve_surface(dev, cctx.zbuf_handle, &zbuf, cctx.client_pid);
            const bool z_write = (cctx.state_flags & abi::k3dStateDepthWrite) != 0u;
            const gpu::core::util::SwRasterState rs{
                (cctx.state_flags & abi::k3dStateBlend) != 0u,
                (cctx.state_flags & abi::k3dStateBlendAdd) != 0u,
                (cctx.state_flags & abi::k3dStateScissor) != 0u,
                cctx.sc_x, cctx.sc_y, cctx.sc_w, cctx.sc_h,
                (cctx.state_flags & abi::k3dStateDepthLeq) != 0u,
                (cctx.state_flags & abi::k3dStateAlphaTest) != 0u,
                (cctx.state_flags & abi::k3dStateBlendMul) != 0u,
                (cctx.state_flags & abi::k3dStateTexMod2x) != 0u,
                (cctx.state_flags & abi::k3dStateTexFilterLin) != 0u};
            if (static_cast<uint64_t>(tri_cnt) * 21u <= static_cast<uint64_t>(words - 4u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u &&
                resolve_surface(dev, arg(2), &tex, cctx.client_pid)) {
                const bool use_z = want_z && zbuf.is_vram;
                if (dst.is_vram && tex.is_vram && (!want_z || zbuf.is_vram) && dev->hw_draw_tex_tris) {
                    if (dev->hw_set_tex_meta) dev->hw_set_tex_meta(dev, 0u, tex.tex_fmt, tex.mip_levels, tex.mip_off);
                    if (dev->hw_draw_tex_tris(dev, dst.vram_off, dst.stride,
                                              use_z ? zbuf.vram_off : 0xFFFFFFFFu, z_write,
                                              tex.vram_off, tex.width, tex.height,
                                              reinterpret_cast<const abi::GpuTexVertex3dZ*>(cs + off + 16u), tri_cnt)) {
                        off += static_cast<size_t>(words) * 4u;
                        continue;
                    }
                }
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const uint16_t b = static_cast<uint16_t>(4u + ti * 21u);
                    surf_draw_tex_tri(dev, dst, tex, want_z ? &zbuf : nullptr, z_write,
                                      static_cast<int32_t>(arg(b + 0)),  static_cast<int32_t>(arg(b + 1)),  static_cast<int32_t>(arg(b + 2)),  arg(b + 3),
                                      static_cast<int32_t>(arg(b + 4)),  static_cast<int32_t>(arg(b + 5)),  static_cast<int32_t>(arg(b + 6)),
                                      static_cast<int32_t>(arg(b + 7)),  static_cast<int32_t>(arg(b + 8)),  static_cast<int32_t>(arg(b + 9)),  arg(b + 10),
                                      static_cast<int32_t>(arg(b + 11)), static_cast<int32_t>(arg(b + 12)), static_cast<int32_t>(arg(b + 13)),
                                      static_cast<int32_t>(arg(b + 14)), static_cast<int32_t>(arg(b + 15)), static_cast<int32_t>(arg(b + 16)), arg(b + 17),
                                      static_cast<int32_t>(arg(b + 18)), static_cast<int32_t>(arg(b + 19)), static_cast<int32_t>(arg(b + 20)), rs);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawDualTexTrisZ && words >= 6u) {
            SurfaceView dst{}, tex0{}, tex1{}, zbuf{};
            const uint32_t tex1_fl = arg(4);
            const uint32_t tri_cnt = arg(5);
            const bool want_z = ((cctx.state_flags & (abi::k3dStateDepthTest | abi::k3dStateStencilTest)) != 0u) &&
                                cctx.zbuf_handle != 0u && resolve_surface(dev, cctx.zbuf_handle, &zbuf, cctx.client_pid);
            const bool z_write = (cctx.state_flags & abi::k3dStateDepthWrite) != 0u;
            if (static_cast<uint64_t>(tri_cnt) * 27u <= static_cast<uint64_t>(words - 6u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u &&
                resolve_surface(dev, arg(2), &tex0, cctx.client_pid) &&
                resolve_surface(dev, arg(3), &tex1, cctx.client_pid)) {
                const bool use_z = want_z && zbuf.is_vram;
                const auto* verts = reinterpret_cast<const abi::GpuDualTexVertex3dZ*>(cs + off + 24u);
                if (dst.is_vram && tex0.is_vram && tex1.is_vram && (!want_z || zbuf.is_vram) &&
                    dev->hw_draw_dual_tex_tris) {
                    if (dev->hw_set_tex_meta) {
                        dev->hw_set_tex_meta(dev, 0u, tex0.tex_fmt, tex0.mip_levels, tex0.mip_off);
                        dev->hw_set_tex_meta(dev, 1u, tex1.tex_fmt, tex1.mip_levels, tex1.mip_off);
                    }
                    if (dev->hw_draw_dual_tex_tris(dev, dst.vram_off, dst.stride,
                                                   use_z ? zbuf.vram_off : 0xFFFFFFFFu, z_write,
                                                   tex0.vram_off, tex0.width, tex0.height,
                                                   tex1.vram_off, tex1.width, tex1.height,
                                                   tex1_fl, verts, tri_cnt)) {
                        off += static_cast<size_t>(words) * 4u;
                        continue;
                    }
                }
                const auto rs0 = make_sw_rs(cctx);
                const auto rs1 = make_sw_rs_tex1(rs0, tex1_fl);
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const auto& v0 = verts[ti * 3u + 0u];
                    const auto& v1 = verts[ti * 3u + 1u];
                    const auto& v2 = verts[ti * 3u + 2u];
                    surf_draw_tex_tri(dev, dst, tex0, want_z ? &zbuf : nullptr, z_write,
                                      v0.x, v0.y, v0.z, v0.rgb, v0.u0, v0.v0, v0.q,
                                      v1.x, v1.y, v1.z, v1.rgb, v1.u0, v1.v0, v1.q,
                                      v2.x, v2.y, v2.z, v2.rgb, v2.u0, v2.v0, v2.q, rs0);
                    surf_draw_tex_tri(dev, dst, tex1, want_z ? &zbuf : nullptr, false,
                                      v0.x, v0.y, v0.z, 0xFFFFFFFFu, v0.u1, v0.v1, v0.q,
                                      v1.x, v1.y, v1.z, 0xFFFFFFFFu, v1.u1, v1.v1, v1.q,
                                      v2.x, v2.y, v2.z, 0xFFFFFFFFu, v2.u1, v2.v1, v2.q, rs1);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawTexTrisF && words >= 4u) {
            SurfaceView dst{}, tex{}, zbuf{};
            const uint32_t tri_cnt = arg(3);
            const bool want_z = ((cctx.state_flags & (abi::k3dStateDepthTest | abi::k3dStateStencilTest)) != 0u) &&
                                cctx.zbuf_handle != 0u && resolve_surface(dev, cctx.zbuf_handle, &zbuf, cctx.client_pid);
            const bool z_write = (cctx.state_flags & abi::k3dStateDepthWrite) != 0u;
            if (static_cast<uint64_t>(tri_cnt) * 24u <= static_cast<uint64_t>(words - 4u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u &&
                resolve_surface(dev, arg(2), &tex, cctx.client_pid)) {
                const bool use_z = want_z && zbuf.is_vram;
                const auto* verts = reinterpret_cast<const abi::GpuWarpVtx1F*>(cs + off + 16u);
                if (dst.is_vram && tex.is_vram && (!want_z || zbuf.is_vram) && dev->hw_draw_tex_tris_f) {
                    if (dev->hw_set_tex_meta) dev->hw_set_tex_meta(dev, 0u, tex.tex_fmt, tex.mip_levels, tex.mip_off);
                    if (dev->hw_draw_tex_tris_f(dev, dst.vram_off, dst.stride,
                                                use_z ? zbuf.vram_off : 0xFFFFFFFFu, z_write,
                                                tex.vram_off, tex.width, tex.height,
                                                verts, tri_cnt)) {
                        off += static_cast<size_t>(words) * 4u;
                        continue;
                    }
                }
                const auto rs = make_sw_rs(cctx);
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const auto& v0 = verts[ti * 3u + 0u];
                    const auto& v1 = verts[ti * 3u + 1u];
                    const auto& v2 = verts[ti * 3u + 2u];
                    surf_draw_tex_tri(dev, dst, tex, want_z ? &zbuf : nullptr, z_write,
                                      static_cast<int32_t>(v0.x), static_cast<int32_t>(v0.y),
                                      warp_z_to_z16(v0.z), v0.color,
                                      warp_uv_to_16(v0.u0), warp_uv_to_16(v0.v0), warp_rhw_to_q16(v0.rhw),
                                      static_cast<int32_t>(v1.x), static_cast<int32_t>(v1.y),
                                      warp_z_to_z16(v1.z), v1.color,
                                      warp_uv_to_16(v1.u0), warp_uv_to_16(v1.v0), warp_rhw_to_q16(v1.rhw),
                                      static_cast<int32_t>(v2.x), static_cast<int32_t>(v2.y),
                                      warp_z_to_z16(v2.z), v2.color,
                                      warp_uv_to_16(v2.u0), warp_uv_to_16(v2.v0), warp_rhw_to_q16(v2.rhw), rs);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dDrawDualTexTrisF && words >= 6u) {
            SurfaceView dst{}, tex0{}, tex1{}, zbuf{};
            const uint32_t tex1_fl = arg(4);
            const uint32_t tri_cnt = arg(5);
            const bool want_z = ((cctx.state_flags & (abi::k3dStateDepthTest | abi::k3dStateStencilTest)) != 0u) &&
                                cctx.zbuf_handle != 0u && resolve_surface(dev, cctx.zbuf_handle, &zbuf, cctx.client_pid);
            const bool z_write = (cctx.state_flags & abi::k3dStateDepthWrite) != 0u;
            if (static_cast<uint64_t>(tri_cnt) * 30u <= static_cast<uint64_t>(words - 6u) &&
                resolve_surface(dev, arg(1), &dst, cctx.client_pid) && dst.bpp == 32u &&
                resolve_surface(dev, arg(2), &tex0, cctx.client_pid) &&
                resolve_surface(dev, arg(3), &tex1, cctx.client_pid)) {
                const bool use_z = want_z && zbuf.is_vram;
                const auto* verts = reinterpret_cast<const abi::GpuWarpVtx2F*>(cs + off + 24u);
                if (dst.is_vram && tex0.is_vram && tex1.is_vram && (!want_z || zbuf.is_vram) &&
                    dev->hw_draw_dual_tex_tris_f) {
                    if (dev->hw_set_tex_meta) {
                        dev->hw_set_tex_meta(dev, 0u, tex0.tex_fmt, tex0.mip_levels, tex0.mip_off);
                        dev->hw_set_tex_meta(dev, 1u, tex1.tex_fmt, tex1.mip_levels, tex1.mip_off);
                    }
                    if (dev->hw_draw_dual_tex_tris_f(dev, dst.vram_off, dst.stride,
                                                     use_z ? zbuf.vram_off : 0xFFFFFFFFu, z_write,
                                                     tex0.vram_off, tex0.width, tex0.height,
                                                     tex1.vram_off, tex1.width, tex1.height,
                                                     tex1_fl, verts, tri_cnt)) {
                        off += static_cast<size_t>(words) * 4u;
                        continue;
                    }
                }
                const auto rs0 = make_sw_rs(cctx);
                const auto rs1 = make_sw_rs_tex1(rs0, tex1_fl);
                for (uint32_t ti = 0; ti < tri_cnt; ++ti) {
                    const auto& v0 = verts[ti * 3u + 0u];
                    const auto& v1 = verts[ti * 3u + 1u];
                    const auto& v2 = verts[ti * 3u + 2u];
                    const int32_t x0 = static_cast<int32_t>(v0.x), y0 = static_cast<int32_t>(v0.y),
                                  z0 = warp_z_to_z16(v0.z), q0 = warp_rhw_to_q16(v0.rhw);
                    const int32_t x1 = static_cast<int32_t>(v1.x), y1 = static_cast<int32_t>(v1.y),
                                  z1 = warp_z_to_z16(v1.z), q1 = warp_rhw_to_q16(v1.rhw);
                    const int32_t x2 = static_cast<int32_t>(v2.x), y2 = static_cast<int32_t>(v2.y),
                                  z2 = warp_z_to_z16(v2.z), q2 = warp_rhw_to_q16(v2.rhw);
                    surf_draw_tex_tri(dev, dst, tex0, want_z ? &zbuf : nullptr, z_write,
                                      x0, y0, z0, v0.color, warp_uv_to_16(v0.u0), warp_uv_to_16(v0.v0), q0,
                                      x1, y1, z1, v1.color, warp_uv_to_16(v1.u0), warp_uv_to_16(v1.v0), q1,
                                      x2, y2, z2, v2.color, warp_uv_to_16(v2.u0), warp_uv_to_16(v2.v0), q2, rs0);
                    surf_draw_tex_tri(dev, dst, tex1, want_z ? &zbuf : nullptr, false,
                                      x0, y0, z0, 0xFFFFFFFFu, warp_uv_to_16(v0.u1), warp_uv_to_16(v0.v1), q0,
                                      x1, y1, z1, 0xFFFFFFFFu, warp_uv_to_16(v1.u1), warp_uv_to_16(v1.v1), q1,
                                      x2, y2, z2, 0xFFFFFFFFu, warp_uv_to_16(v2.u1), warp_uv_to_16(v2.v1), q2, rs1);
                }
            }
        } else if (op == abi::GpuCmdOp::k3dSetAlphaFunc && words >= 3u) {
            cctx.alpha_func = arg(1);
            cctx.alpha_ref = static_cast<uint8_t>(arg(2) & 0xFFu);
            if (dev->hw_set_alpha_func) {
                dev->hw_set_alpha_func(dev, cctx.alpha_func, cctx.alpha_ref);
            }
        } else if (op == abi::GpuCmdOp::k3dSetFog && words >= 3u) {
            cctx.fog_enabled = (arg(1) != 0u);
            cctx.fog_rgb = arg(2) & 0x00FFFFFFu;
            if (dev->hw_set_fog) {
                dev->hw_set_fog(dev, cctx.fog_enabled, cctx.fog_rgb);
            }
        } else if (op == abi::GpuCmdOp::kTexUpload16 && words >= 7u) {
            SurfaceView tex{};
            const uint32_t lvl = arg(2), x = arg(3), y = arg(4), w = arg(5), h = arg(6);
            const uint64_t need_words = (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) + 1u) / 2u;
            if (lvl <= 4u && w > 0u && h > 0u && need_words <= static_cast<uint64_t>(words - 7u) &&
                resolve_surface(dev, arg(1), &tex, cctx.client_pid) && tex.bpp == 16u) {
                const uint32_t lw = (tex.width >> lvl) ? (tex.width >> lvl) : 1u;
                const uint32_t lh = (tex.height >> lvl) ? (tex.height >> lvl) : 1u;
                const uint32_t byte_off = (lvl == 0u) ? 0u
                    : ((tex.mip_off[lvl - 1u] >= tex.vram_off) ? (tex.mip_off[lvl - 1u] - tex.vram_off) : 0u);
                if ((lvl == 0u || (lvl < tex.mip_levels && tex.mip_off[lvl - 1u] != 0u)) &&
                    x <= lw && w <= lw - x && y <= lh && h <= lh - y) {
                    if (tex.is_vram && dev->hw_wait_idle) dev->hw_wait_idle(dev);
                    auto* base16 = reinterpret_cast<volatile uint16_t*>(
                        reinterpret_cast<volatile uint8_t*>(tex.pixels) + byte_off);
                    const auto* src16 = reinterpret_cast<const uint16_t*>(cs + off + 28u);
                    for (uint32_t row = 0; row < h; ++row) {
                        volatile uint16_t* drow = base16 + (y + row) * lw + x;
                        for (uint32_t col = 0; col < w; ++col) {
                            drow[col] = src16[row * w + col];
                        }
                    }
                }
            }
        } else if (op == abi::GpuCmdOp::kTexUploadLevel && words >= 7u) {
            SurfaceView tex{};
            const uint32_t lvl = arg(2), x = arg(3), y = arg(4), w = arg(5), h = arg(6);
            if (lvl <= 4u && w > 0u && h > 0u &&
                static_cast<uint64_t>(w) * static_cast<uint64_t>(h) <= static_cast<uint64_t>(words - 7u) &&
                resolve_surface(dev, arg(1), &tex, cctx.client_pid) && tex.bpp == 32u) {
                const uint32_t lw = (tex.width >> lvl) ? (tex.width >> lvl) : 1u;
                const uint32_t lh = (tex.height >> lvl) ? (tex.height >> lvl) : 1u;
                const uint32_t byte_off = (lvl == 0u) ? 0u
                    : ((tex.mip_off[lvl - 1u] >= tex.vram_off) ? (tex.mip_off[lvl - 1u] - tex.vram_off) : 0u);
                if ((lvl == 0u || (lvl < tex.mip_levels && tex.mip_off[lvl - 1u] != 0u)) &&
                    x <= lw && w <= lw - x && y <= lh && h <= lh - y) {
                    bool hw_ok = false;
                    if (dev->hw_upload_tex && tex.is_vram) {
                        uint32_t tmp[512];
                        const uint32_t tw = (w <= 512u) ? w : 512u;
                        const uint32_t srows = (tw > 0u) ? (512u / tw) : 1u;
                        hw_ok = true;
                        for (uint32_t sy = 0u; sy < h && hw_ok; sy += srows) {
                            const uint32_t rh = (sy + srows <= h) ? srows : (h - sy);
                            for (uint32_t sx = 0u; sx < w && hw_ok; sx += tw) {
                                const uint32_t rw = (sx + tw <= w) ? tw : (w - sx);
                                for (uint32_t rr = 0u; rr < rh; ++rr) {
                                    for (uint32_t rc = 0u; rc < rw; ++rc) {
                                        tmp[rr * rw + rc] = arg(static_cast<uint16_t>(7u + (sy + rr) * w + (sx + rc)));
                                    }
                                }
                                if (!dev->hw_upload_tex(dev, tex.vram_off + byte_off, lw, lh,
                                                        x + sx, y + sy, rw, rh, tmp)) {
                                    hw_ok = false;
                                }
                            }
                        }
                    }
                    if (!hw_ok) {
                        if (tex.is_vram && dev->hw_wait_idle) dev->hw_wait_idle(dev);
                        auto* base32 = reinterpret_cast<volatile uint32_t*>(
                            reinterpret_cast<volatile uint8_t*>(tex.pixels) + byte_off);
                        for (uint32_t row = 0; row < h; ++row) {
                            volatile uint32_t* drow = base32 + (y + row) * lw + x;
                            for (uint32_t col = 0; col < w; ++col) {
                                drow[col] = abi::cpu_to_le32(arg(static_cast<uint16_t>(7u + row * w + col)));
                            }
                        }
                    }
                }
            }
        } else if (op == abi::GpuCmdOp::k3dSetStencil && words >= 8u) {
            cctx.stencil_func = arg(1);
            cctx.stencil_ref = static_cast<uint8_t>(arg(2) & 0xFFu);
            cctx.stencil_mask = static_cast<uint8_t>(arg(3) & 0xFFu);
            cctx.stencil_writemask = static_cast<uint8_t>(arg(4) & 0xFFu);
            cctx.stencil_sfail = arg(5);
            cctx.stencil_zfail = arg(6);
            cctx.stencil_zpass = arg(7);
            if (dev->hw_set_stencil) {
                dev->hw_set_stencil(dev, cctx.stencil_func, cctx.stencil_ref, cctx.stencil_mask,
                                    cctx.stencil_writemask, cctx.stencil_sfail, cctx.stencil_zfail,
                                    cctx.stencil_zpass);
            }
        } else if (op == abi::GpuCmdOp::k3dClearDepthStencil && words >= 4u) {
            SurfaceView zbuf{};
            const uint32_t z24_s8 = arg(2);
            const uint32_t cmask  = arg(3);
            if (resolve_surface(dev, arg(1), &zbuf, cctx.client_pid) && zbuf.bpp == 32u) {
                if (!(zbuf.is_vram && dev->hw_clear_z24s8 &&
                      dev->hw_clear_z24s8(dev, zbuf.vram_off, zbuf.stride, zbuf.width, zbuf.height, z24_s8, cmask))) {
                    const uint32_t wmask = ((cmask & 1u) ? 0x00FFFFFFu : 0u) | ((cmask & 2u) ? 0xFF000000u : 0u);
                    if (wmask != 0u && zbuf.pixels) {
                        for (uint32_t row = 0; row < zbuf.height; ++row) {
                            volatile uint32_t* drow = zbuf.pixels + row * zbuf.stride;
                            for (uint32_t col = 0; col < zbuf.width; ++col) {
                                const uint32_t cur = abi::le32_to_cpu(drow[col]);
                                drow[col] = abi::cpu_to_le32((cur & ~wmask) | (z24_s8 & wmask));
                            }
                        }
                    }
                }
            }
        }
        off += static_cast<size_t>(words) * 4u;
    }
    return 0;
}

void handle_drm_req(abi::IoRing& ring, fb::FbDev* dev, DrmClientCtx& cctx, const char* buf, size_t len) {
    abi::DrmResp resp{};
    resp.status = abi::kErrInval;
    if (!dev || !buf || len < sizeof(abi::DrmReq)) {
        cctx.last_resp = resp;
        return;
    }
    abi::DrmReq req{};
    auto* dst_b = reinterpret_cast<uint8_t*>(&req);
    for (size_t i = 0; i < sizeof(req); ++i) dst_b[i] = static_cast<uint8_t>(buf[i]);

    resp.op = req.op;
    resp.width = dev->width;
    resp.height = dev->height;
    resp.pitch = dev->pitch;
    resp.bpp = dev->bpp;
    resp.caps = abi::kDrmCapDumbBuffer | abi::kDrmCapVramBo | abi::kDrmCapPageFlip | abi::kDrmCap2dAccel |
                (dev->hw_3d_accel ? abi::kDrmCap3dAccel : 0u) |
                (dev->hw_dual_tex ? abi::kDrmCapDualTex : 0u) |
                (dev->hw_warp1    ? abi::kDrmCapWarp1   : 0u) |
                (dev->hw_tex16    ? abi::kDrmCapTex16   : 0u) |
                (dev->hw_stencil  ? abi::kDrmCapStencil : 0u);
    const char* dname = dev->name ? dev->name : "none";
    for (size_t i = 0; i < sizeof(resp.driver) - 1 && dname[i] != '\0'; ++i) resp.driver[i] = dname[i];

    size_t vram_total = dev->vram_bytes ? dev->vram_bytes : dev->fb_bytes;
    if (dev->hw_cursor && vram_total > 16384u) vram_total -= 16384u;
    const auto op = static_cast<abi::DrmOp>(req.op);
    if (op == abi::DrmOp::kGetResources) {
        resp.status = 0;
        resp.handle = g_active_crtc_handle;
        resp.size = static_cast<uint32_t>(vram_total);
        resp.fence_seq = g_drm_fence_seq;
    } else if (op == abi::DrmOp::kGemCreate) {
        const uint32_t w = req.width ? req.width : dev->width;
        const uint32_t h = req.height ? req.height : dev->height;
        const uint8_t tex_fmt = (req.flags & abi::kGemFlagFmtRgb565)   ? 1u
                              : (req.flags & abi::kGemFlagFmtArgb4444) ? 2u
                              : (req.flags & abi::kGemFlagFmtArgb1555) ? 3u : 0u;
        const bool is_z24s8 = (req.flags & abi::kGemFlagDepth24S8) != 0u;
        const uint32_t bpp = req.bpp ? req.bpp : (is_z24s8 ? 32u : (((req.flags & abi::kGemFlagDepth) || tex_fmt != 0u) ? 16u : 32u));
        if ((bpp != 16u && bpp != 32u) || w == 0 || h == 0 || w > 4096u || h > 4096u) {
            resp.status = abi::kErrInval;
            cctx.last_resp = resp;
            return;
        }
        const uint64_t pitch64 = (w == dev->width && bpp == dev->bpp && (req.flags & abi::kGemFlagMipmap) == 0u)
                                     ? static_cast<uint64_t>(dev->pitch)
                                     : (static_cast<uint64_t>(w) * (bpp / 8u));
        uint64_t bytes64 = pitch64 * static_cast<uint64_t>(h);
        uint8_t mip_levels = 1u;
        uint32_t mip_rel[4]{};
        if ((req.flags & abi::kGemFlagMipmap) != 0u && w >= 16u && h >= 16u &&
            (w & (w - 1u)) == 0u && (h & (h - 1u)) == 0u) {
            uint32_t mw = w, mh = h;
            for (uint32_t l = 1u; l <= 4u && mw >= 16u && mh >= 16u; ++l) {
                mw >>= 1; mh >>= 1;
                bytes64 = (bytes64 + 31u) & ~uint64_t(31u);
                mip_rel[l - 1u] = static_cast<uint32_t>(bytes64);
                bytes64 += static_cast<uint64_t>(mw) * static_cast<uint64_t>(mh) * (bpp / 8u);
                mip_levels = static_cast<uint8_t>(l + 1u);
            }
        }
        const uint32_t pitch = static_cast<uint32_t>(pitch64);
        const uint32_t bytes = (bytes64 <= 64u * 1024u * 1024u) ? static_cast<uint32_t>(bytes64) : 0u;
        size_t slot = kMaxGemBos;
        for (size_t i = 0; i < kMaxGemBos; ++i) {
            if (!g_gem_bos[i].used) { slot = i; break; }
        }
        if (slot == kMaxGemBos || bytes == 0) {
            resp.status = abi::kErrNoMem;
        } else if ((req.flags & (abi::kGemFlagVram | abi::kGemFlagScanout | abi::kGemFlagDepth | abi::kGemFlagDepth24S8)) != 0u) {
            uint32_t voff = 0u;
            if ((req.flags & abi::kGemFlagScanout) != 0u && g_vram_next_off == 0u) {
                voff = 0u;
            } else {
                const uint32_t min_off = static_cast<uint32_t>((dev->fb_bytes + 4095u) & ~4095u);
                voff = (g_vram_next_off > min_off) ? g_vram_next_off : min_off;
            }
            const uint32_t aligned_sz = (bytes + 4095u) & ~4095u;
            if (!dev->pixels || static_cast<size_t>(voff) + bytes > vram_total) {
                // Fallback for devices without offscreen VRAM (e.g. bochs-vbe / boot-fb):
                // carve non-scanout texture/depth BOs from a single lazy-mapped 32 MiB slab.
                if ((req.flags & abi::kGemFlagScanout) == 0u && aligned_sz <= 8u * 1024u * 1024u) {
                    if (g_tex_slab_va == 0) {
                        uint64_t sva = 0;
                        abi::Sqe mp = usr::make_sqe(abi::OpCode::kMap, 0, 0,
                                                    static_cast<uint32_t>(kTexSlabBytes),
                                                    abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 202);
                        mp.aux[0] = reinterpret_cast<uintptr_t>(&sva);
                        if (usr::ring_call(ring, mp) == 0 && sva != 0) {
                            g_tex_slab_va = static_cast<uintptr_t>(sva);
                        }
                    }
                    if (g_tex_slab_va != 0 && g_tex_slab_off + aligned_sz <= kTexSlabBytes) {
                        const uintptr_t va = g_tex_slab_va + g_tex_slab_off;
                        g_tex_slab_off += aligned_sz;
                        GemBo& bo = g_gem_bos[slot];
                        bo = GemBo{};
                        bo.used = true;
                        bo.handle = g_next_gem_handle++;
                        bo.owner_pid = cctx.client_pid;
                        bo.flags = req.flags & ~abi::kGemFlagVram;
                        bo.width = w;
                        bo.height = h;
                        bo.pitch = pitch;
                        bo.bpp = bpp;
                        bo.size = bytes;
                        bo.is_kmap = false; // slab-backed, do not individually unmap
                        bo.pixels = reinterpret_cast<volatile uint32_t*>(va);
                        resp.status = 0;
                        resp.handle = bo.handle;
                        resp.width = bo.width;
                        resp.height = bo.height;
                        resp.pitch = bo.pitch;
                        resp.bpp = bo.bpp;
                        resp.size = bo.size;
                    } else {
                        resp.status = abi::kErrNoMem;
                    }
                } else {
                    resp.status = abi::kErrNoMem;
                }
            } else {
                if (voff + aligned_sz > g_vram_next_off) g_vram_next_off = voff + aligned_sz;
                GemBo& bo = g_gem_bos[slot];
                bo = GemBo{};
                bo.used = true;
                bo.handle = g_next_gem_handle++;
                bo.owner_pid = cctx.client_pid;
                bo.flags = req.flags;
                bo.width = w;
                bo.height = h;
                bo.pitch = pitch;
                bo.bpp = bpp;
                bo.size = bytes;
                bo.vram_off = voff;
                bo.tex_fmt = tex_fmt;
                bo.mip_levels = mip_levels;
                for (uint32_t k = 0; k < 4u; ++k) {
                    bo.mip_off[k] = (mip_rel[k] != 0u) ? (voff + mip_rel[k]) : 0u;
                }
                bo.pixels = dev->pixels + (voff / 4u);
                resp.status = 0;
                resp.handle = bo.handle;
                resp.width = bo.width;
                resp.height = bo.height;
                resp.pitch = bo.pitch;
                resp.bpp = bo.bpp;
                resp.size = bo.size;
                resp.vram_off = bo.vram_off;
            }
        } else {
            // SHM-backed zero-copy CPU-mappable GEM BO (up to 4096 bytes per BO page).
            if (bytes > 4096u) {
                resp.status = abi::kErrNoMem;
            } else {
                const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 201));
                char* va = (sid > 0) ? map_client_shm(ring, static_cast<uint32_t>(sid)) : nullptr;
                if (!va) {
                    resp.status = abi::kErrNoMem;
                } else {
                    for (size_t i = 0; i < 4096u; ++i) va[i] = 0;
                    GemBo& bo = g_gem_bos[slot];
                    bo = GemBo{};
                    bo.used = true;
                    bo.handle = g_next_gem_handle++;
                    bo.owner_pid = cctx.client_pid;
                    bo.flags = req.flags | abi::kGemFlagShm;
                    bo.width = w;
                    bo.height = h;
                    bo.pitch = pitch;
                    bo.bpp = bpp;
                    bo.size = bytes;
                    bo.shm_id = static_cast<uint32_t>(sid);
                    bo.pixels = reinterpret_cast<volatile uint32_t*>(va);
                    resp.status = 0;
                    resp.handle = bo.handle;
                    resp.width = bo.width;
                    resp.height = bo.height;
                    resp.pitch = bo.pitch;
                    resp.bpp = bo.bpp;
                    resp.size = bo.size;
                    resp.shm_id = bo.shm_id;
                }
            }
        }
    } else if (op == abi::DrmOp::kGemClose) {
        resp.status = abi::kErrNoEnt;
        for (size_t i = 0; i < kMaxGemBos; ++i) {
            if (g_gem_bos[i].used && g_gem_bos[i].handle == req.handle) {
                if (!bo_accessible(g_gem_bos[i], cctx.client_pid)) {
                    resp.status = abi::kErrPerm;
                    break;
                }
                if (g_active_crtc_handle == req.handle) g_active_crtc_handle = abi::kDrmHandleScanout;
                if (g_gem_bos[i].is_kmap && g_gem_bos[i].pixels) {
                    const uint32_t unmap_sz = (g_gem_bos[i].size + 4095u) & ~4095u;
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0,
                                                       reinterpret_cast<uintptr_t>(g_gem_bos[i].pixels),
                                                       unmap_sz, 0, 203));
                }
                g_gem_bos[i] = GemBo{};
                uint32_t max_end = 0u;
                for (size_t j = 0; j < kMaxGemBos; ++j) {
                    if (g_gem_bos[j].used &&
                        (g_gem_bos[j].flags & (abi::kGemFlagVram | abi::kGemFlagScanout |
                                               abi::kGemFlagDepth | abi::kGemFlagDepth24S8)) != 0u &&
                        dev->pixels && g_gem_bos[j].pixels == dev->pixels + (g_gem_bos[j].vram_off / 4u)) {
                        const uint32_t end = g_gem_bos[j].vram_off + ((g_gem_bos[j].size + 4095u) & ~4095u);
                        if (end > max_end) max_end = end;
                    }
                }
                g_vram_next_off = max_end;
                resp.status = 0;
                break;
            }
        }
    } else if (op == abi::DrmOp::kModeSetCrtc) {
        if (req.width != 0 && req.height != 0 &&
            (req.width != dev->width || req.height != dev->height) && dev->hw_set_mode) {
            if (!dev->hw_set_mode(dev, req.width, req.height, req.bpp ? req.bpp : 32u)) {
                resp.status = abi::kErrInval;
                cctx.last_resp = resp;
                return;
            }
            resp.width = dev->width;
            resp.height = dev->height;
            resp.pitch = dev->pitch;
            resp.bpp = dev->bpp;
        }
        SurfaceView s{};
        bool perm_denied = false;
        if (resolve_surface(dev, req.handle, &s, cctx.client_pid, &perm_denied)) {
            g_active_crtc_handle = req.handle;
            if (s.is_vram && dev->hw_set_scanout) {
                dev->hw_set_scanout(dev, s.vram_off, false);
            }
            ++g_drm_fence_seq;
            resp.status = 0;
            resp.handle = g_active_crtc_handle;
            resp.fence_seq = g_drm_fence_seq;
        } else {
            resp.status = perm_denied ? abi::kErrPerm : abi::kErrNoEnt;
        }
    } else if (op == abi::DrmOp::kPageFlip) {
        SurfaceView dst{}, src{};
        bool perm_denied = false;
        if (resolve_surface(dev, abi::kDrmHandleScanout, &dst, cctx.client_pid) &&
            resolve_surface(dev, req.handle, &src, cctx.client_pid, &perm_denied)) {
            if (src.is_vram && dev->hw_set_scanout) {
                const bool vsync = (req.flags & abi::kPageFlipFlagVsync) != 0u;
                dev->hw_set_scanout(dev, src.vram_off, vsync);
            } else if (src.pixels != dst.pixels) {
                const uint32_t w = req.width ? req.width : src.width;
                const uint32_t h = req.height ? req.height : src.height;
                surf_blit_2d(dev, dst, src, req.x, req.y, 0, 0, w, h);
            }
            ++g_drm_fence_seq;
            resp.status = 0;
            resp.handle = req.handle;
            resp.fence_seq = g_drm_fence_seq;
        } else {
            resp.status = perm_denied ? abi::kErrPerm : abi::kErrNoEnt;
        }
    } else if (op == abi::DrmOp::kCsSubmit) {
        const uint8_t* cs_ptr = nullptr;
        size_t cs_len = req.cs_bytes;
        if (req.cs_shm_id != 0) {
            char* cshm = map_client_shm(ring, req.cs_shm_id);
            if (cshm && req.cs_shm_off <= kFbShmMaxBytes && cs_len <= kFbShmMaxBytes - req.cs_shm_off) {
                cs_ptr = reinterpret_cast<const uint8_t*>(cshm + req.cs_shm_off);
            }
        } else if (len >= sizeof(abi::DrmReq) && cs_len <= len - sizeof(abi::DrmReq)) {
            cs_ptr = reinterpret_cast<const uint8_t*>(buf + sizeof(abi::DrmReq));
        }
        resp.status = exec_drm_cs(dev, cctx, cs_ptr, cs_len);
        if (resp.status == 0) {
            ++g_drm_fence_seq;
            resp.fence_seq = g_drm_fence_seq;
        }
    } else if (op == abi::DrmOp::kReadPixels) {
        if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
        const uint32_t target_h = (req.handle != 0u) ? req.handle : g_active_crtc_handle;
        SurfaceView s{};
        bool perm_denied = false;
        char* cshm = (req.cs_shm_id != 0) ? map_client_shm(ring, req.cs_shm_id) : nullptr;
        if (!resolve_surface(dev, target_h, &s, cctx.client_pid, &perm_denied)) {
            resp.status = perm_denied ? abi::kErrPerm : abi::kErrInval;
        } else if (s.bpp != 32u || !cshm || req.width == 0 || req.height == 0) {
            resp.status = abi::kErrInval;
        } else if (req.x >= s.width || req.y >= s.height) {
            resp.status = abi::kErrInval;
        } else {
            const uint32_t rw = (req.width <= s.width - req.x) ? req.width : (s.width - req.x);
            const uint32_t rh = (req.height <= s.height - req.y) ? req.height : (s.height - req.y);
            const uint64_t need64 = static_cast<uint64_t>(rw) * static_cast<uint64_t>(rh) * 4u;
            if (req.cs_shm_off > kFbShmMaxBytes || need64 > static_cast<uint64_t>(kFbShmMaxBytes - req.cs_shm_off)) {
                resp.status = abi::kErrNoMem;
            } else {
                const size_t need = static_cast<size_t>(need64);
                auto* out = reinterpret_cast<uint32_t*>(cshm + req.cs_shm_off);
                size_t k = 0;
                for (uint32_t row = 0; row < rh; ++row) {
                    const volatile uint32_t* src = s.pixels + static_cast<size_t>(req.y + row) * s.stride + req.x;
                    for (uint32_t col = 0; col < rw; ++col) {
                        out[k++] = abi::le32_to_cpu(src[col]);
                    }
                }
                resp.status = 0;
                resp.width = rw;
                resp.height = rh;
                resp.size = static_cast<uint32_t>(need);
            }
        }
    }
    cctx.last_resp = resp;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    fb::FbDev* dev = fb::probe_fb(ring);

    static constexpr char kCtlPath[]  = "/dev/fb0/ctl";
    static constexpr char kDataPath[] = "/dev/fb0/data";
    static constexpr char kDrmPath[]  = "/dev/dri/card0";

    // Register ctl first so control writes drain ahead of data reads in kIpcRecvAny.
    const int32_t ep_ctl = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kCtlPath), sizeof(kCtlPath) - 1, 0, 100));
    const int32_t ep_data = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kDataPath), sizeof(kDataPath) - 1, 0, 101));
    const int32_t ep_drm = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kDrmPath), sizeof(kDrmPath) - 1, 0, 102));

    abi::IpcMsg msg{};
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcRecv, abi::kIpcRecvAny,
            reinterpret_cast<uintptr_t>(&msg), sizeof(msg), 0, 104));
        if (r <= 0) continue;

        const int32_t ep = static_cast<int32_t>(msg.reserved);
        int32_t reply_code = 0;
        char* shm = nullptr;
        if (msg.shm_id != 0) {
            if (msg.shm_offset > kFbShmMaxBytes || msg.len > kFbShmMaxBytes - msg.shm_offset) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                   0, 0, static_cast<uint32_t>(abi::kErrInval), 105));
                continue;
            }
            shm = map_client_shm(ring, msg.shm_id);
            if (!shm) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                   0, 0, static_cast<uint32_t>(abi::kErrInval), 105));
                continue;
            }
        } else if (msg.len > sizeof(msg.data)) {
            msg.len = sizeof(msg.data);
        }
        char* buf = shm ? (shm + msg.shm_offset) : msg.data;

        if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (msg.shm_id == 0 || !shm) {
                reply_code = abi::kErrInval;
            } else if (ep == ep_ctl && buf) {
                char out[128]{};
                size_t p = 0;
                if (dev) {
                    p = usr::append_uint(out, p, dev->width);
                    out[p++] = 'x';
                    p = usr::append_uint(out, p, dev->height);
                    out[p++] = 'x';
                    p = usr::append_uint(out, p, dev->bpp);
                    p = usr::append_str(out, p, " pitch=");
                    p = usr::append_uint(out, p, dev->pitch);
                    p = usr::append_str(out, p, " fmt=xrgb8888 drv=");
                    p = usr::append_str(out, p, dev->name ? dev->name : "none");
                    p = usr::append_str(out, p, " hw=");
                    p = usr::append_uint(out, p, dev->hw_present ? 1u : 0u);
                    p = usr::append_str(out, p, " hw_cursor=");
                    p = usr::append_uint(out, p, dev->hw_cursor ? 1u : 0u);
                    if (dev->hw_warp1 || dev->hw_dual_tex) {
                        p = usr::append_str(out, p, " warp=1");
                    } else if (dev->hw_warp_info != 0u) {
                        p = usr::append_str(out, p, " warp_err=");
                        p = usr::append_uint(out, p, dev->hw_warp_info);
                    }
                } else {
                    p = usr::append_str(out, p, "NO-FB");
                }
                const size_t n = (p < msg.len) ? p : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = out[i];
                if (n < msg.len) buf[n] = '\0';
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_drm && buf) {
                DrmClientCtx& cctx = get_drm_client(msg.client_id);
                const size_t n = (sizeof(cctx.last_resp) < msg.len) ? sizeof(cctx.last_resp) : msg.len;
                const auto* src = reinterpret_cast<const uint8_t*>(&cctx.last_resp);
                for (size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(src[i]);
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_data && buf && dev && dev->pixels) {
                const size_t off = static_cast<size_t>(msg.file_offset);
                if (off < dev->fb_bytes) {
                    size_t n = msg.len;
                    if (n > dev->fb_bytes - off) n = dev->fb_bytes - off;
                    const auto* src = reinterpret_cast<const volatile uint8_t*>(dev->pixels) + off;
                    for (size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(src[i]);
                    reply_code = static_cast<int32_t>(n);
                }
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            if (ep == ep_ctl && buf && msg.len > 0 && dev) {
                if (starts_with(buf, msg.len, "clear ")) {
                    size_t pos = 6;
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, 0, 0, dev->width, dev->height, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "rect ")) {
                    size_t pos = 5;
                    const uint32_t x = parse_dec(buf, msg.len, &pos);
                    const uint32_t y = parse_dec(buf, msg.len, &pos);
                    const uint32_t w = parse_dec(buf, msg.len, &pos);
                    const uint32_t h = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, x, y, w, h, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "pixel ")) {
                    size_t pos = 6;
                    const uint32_t x = parse_dec(buf, msg.len, &pos);
                    const uint32_t y = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, x, y, 1, 1, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "scroll ")) {
                    size_t pos = 7;
                    const uint32_t dy = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_scroll_up(dev, dy, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "cursor_shape ") || starts_with(buf, msg.len, "cursor ")) {
                    static uint8_t cur_asset[1280]{};
                    static size_t cur_asset_len = 0;
                    static bool cur_asset_tried = false;
                    static bool cursor_inited = false;
                    auto ensure_cursor_asset = [&]() -> bool {
                        if (cur_asset_tried) return cur_asset_len > 0;
                        cur_asset_tried = true;
                        static constexpr const char* kPaths[3] = {
                            "/ext2/etc/cursor.cur", "/fs/etc/cursor.cur", "/boot/cursor.cur",
                        };
                        for (size_t i = 0; i < 3; ++i) {
                            const int32_t cfd = usr::p9_open(ring, kPaths[i], abi::kOpenRead);
                            if (cfd >= 0) {
                                const int32_t cn = usr::p9_read(ring, cfd, reinterpret_cast<char*>(cur_asset), sizeof(cur_asset));
                                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 129));
                                if (cn > 0 && abi::cursor::valid_asset(cur_asset, static_cast<size_t>(cn))) {
                                    cur_asset_len = static_cast<size_t>(cn);
                                    return true;
                                }
                            }
                        }
                        return false;
                    };
                    auto apply_shape = [&](abi::cursor::Shape sh) {
                        if (!dev->hw_cursor || !dev->hw_cursor_set || !ensure_cursor_asset()) return;
                        static uint32_t cbuf[64u * 64u];
                        uint32_t hx = 0, hy = 0;
                        if (abi::cursor::decode_asset_argb64x64(cur_asset, cur_asset_len, sh, cbuf, &hx, &hy)) {
                            dev->hw_cursor_set(dev, cbuf, hx, hy);
                            cursor_inited = true;
                        }
                    };
                    if (starts_with(buf, msg.len, "cursor_shape ")) {
                        size_t pos = 13;
                        const uint32_t sh_id = parse_dec(buf, msg.len, &pos);
                        const auto sh = (sh_id <= 3u) ? static_cast<abi::cursor::Shape>(sh_id) : abi::cursor::Shape::kArrow;
                        apply_shape(sh);
                    } else {
                        size_t pos = 7;
                        const int32_t cx = static_cast<int32_t>(parse_dec(buf, msg.len, &pos));
                        const int32_t cy = static_cast<int32_t>(parse_dec(buf, msg.len, &pos));
                        uint32_t vis = 1u;
                        if (pos < msg.len) vis = parse_dec(buf, msg.len, &pos);
                        if (dev->hw_cursor && dev->hw_cursor_set && dev->hw_cursor_move) {
                            if (!cursor_inited) apply_shape(abi::cursor::Shape::kArrow);
                            dev->hw_cursor_move(dev, cx, cy, vis != 0u);
                        }
                    }
                    reply_code = static_cast<int32_t>(msg.len);
                } else {
                    reply_code = abi::kErrInval;
                }
            } else if (ep == ep_drm && buf) {
                DrmClientCtx& cctx = get_drm_client(msg.client_id);
                handle_drm_req(ring, dev, cctx, buf, msg.len);
                reply_code = (cctx.last_resp.status == 0) ? static_cast<int32_t>(msg.len) : cctx.last_resp.status;
            } else if (ep == ep_data && buf && dev && dev->pixels) {
                const size_t off = static_cast<size_t>(msg.file_offset);
                if (off < dev->fb_bytes) {
                    size_t n = msg.len;
                    if (n > dev->fb_bytes - off) n = dev->fb_bytes - off;
                    if ((off & 3u) == 0u && (n & 3u) == 0u) {
                        auto* dst32 = dev->pixels + (off / 4u);
                        const auto* src8 = reinterpret_cast<const uint8_t*>(buf);
                        const size_t words = n / 4u;
                        for (size_t i = 0; i < words; ++i) {
                            dst32[i] = abi::cpu_to_le32(abi::rd_le32(src8 + i * 4u));
                        }
                    } else {
                        auto* dst = reinterpret_cast<volatile uint8_t*>(dev->pixels) + off;
                        for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(buf[i]);
                    }
                    reply_code = static_cast<int32_t>(n);
                }
            } else {
                reply_code = abi::kErrInval;
            }
        }

        usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(reply_code), 105));
    }
}
