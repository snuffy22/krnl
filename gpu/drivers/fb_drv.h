// Framebuffer and GPU driver interface and probe declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/drm.h"
#include "abi/endian.h"
#include "abi/pci.h"
#include "common/ring_client.h"
#include "core/pipe.h"

namespace fb {

struct FbDev {
    const char* name = nullptr;
    bool hw_present = false;
    bool hw_2d_accel = false;
    bool hw_3d_accel = false;
    bool hw_dual_tex = false;
    bool hw_warp1 = false;
    bool hw_tex16 = false;
    bool hw_stencil = false;
    bool hw_cursor = false;
    uint32_t hw_warp_info = 0;
    const char* hw_info = nullptr; // Driver bring-up status reported via /dev/fb0/ctl
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0; // bytes per scanline
    uint32_t bpp = 32;
    volatile uint32_t* pixels = nullptr;
    size_t fb_bytes = 0;   // active scanout size
    size_t vram_bytes = 0; // total mapped VRAM aperture (for multi-BO / double-buffering / 3D)

    // Optional hardware 2D acceleration & KMS hooks (nullptr = software fallback in gpu-srv).
    bool (*hw_fill_rect)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) = nullptr;
    bool (*hw_blit_2d)(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                       uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) = nullptr;
    bool (*hw_blit_mono1bpp)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t fg_rgb, uint32_t bg_rgb,
                             const uint8_t* bits, size_t bits_len) = nullptr;
    bool (*hw_set_mode)(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) = nullptr;
    bool (*hw_set_scanout)(FbDev* self, uint32_t vram_off, bool vsync) = nullptr;
    void (*hw_wait_idle)(FbDev* self) = nullptr;
    // Hardware 16-bit depth (Z) and 24-bit Z + 8-bit stencil buffer clears.
    bool (*hw_clear_z16)(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint16_t z16) = nullptr;
    bool (*hw_clear_z24s8)(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                           uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) = nullptr;
    // Hardware 3D Gouraud-shaded triangle rasterizer (Matrox G400 DR0..DR15 + DWG_TRAP, optional 16-bit Z).
    bool (*hw_draw_gouraud_tri)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                                int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                                int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) = nullptr;
    // Hardware 3D perspective-correct textured + Gouraud-modulated triangle rasterizer (Matrox G400 TMU + Z).
    bool (*hw_draw_tex_tri)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                            uint32_t z_vram_off, bool z_write,
                            uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                            int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                            int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                            int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) = nullptr;
    // Optional hardware batched 3D WARP triangle rasterizers (Matrox G400/G450/G550 WARP + Dual-TMU).
    bool (*hw_draw_tex_tris)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) = nullptr;
    bool (*hw_draw_dual_tex_tris)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) = nullptr;
    bool (*hw_draw_tex_tris_f)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                               uint32_t z_vram_off, bool z_write,
                               uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                               const abi::GpuWarpVtx1F* verts, uint32_t tri_count) = nullptr;
    bool (*hw_draw_dual_tex_tris_f)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                    uint32_t z_vram_off, bool z_write,
                                    uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                    uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                    uint32_t tex1_flags,
                                    const abi::GpuWarpVtx2F* verts, uint32_t tri_count) = nullptr;
    // Optional hardware texture upload hook (used by VirtIO-GPU VirGL host textures).
    bool (*hw_upload_tex)(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          const uint32_t* pixels) = nullptr;
    // Optional 3D pipeline state (blend/scissor/alpha/fog/tex-meta) and programmable shader hooks.
    void (*hw_set_3d_state)(FbDev* self, uint32_t state_flags,
                            uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) = nullptr;
    void (*hw_set_alpha_func)(FbDev* self, uint32_t func, uint8_t ref8) = nullptr;
    void (*hw_set_fog)(FbDev* self, bool enabled, uint32_t rgb) = nullptr;
    void (*hw_set_stencil)(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                           uint32_t sfail, uint32_t zfail, uint32_t zpass) = nullptr;
    void (*hw_set_z_format)(FbDev* self, bool z24s8) = nullptr;
    void (*hw_set_tex_meta)(FbDev* self, uint32_t unit, uint8_t fmt,
                            uint8_t mip_levels, const uint32_t mip_off[4]) = nullptr;
    bool (*hw_create_shader)(FbDev* self, uint32_t shader_id, uint32_t stage,
                             const char* tgsi, size_t len) = nullptr;
    bool (*hw_bind_shader)(FbDev* self, uint32_t stage, uint32_t shader_id) = nullptr;
    // Reserved for future full WARP / VirGL 3D command stream submission.
    bool (*hw_submit_3d)(FbDev* self, const uint8_t* cs, size_t cs_bytes) = nullptr;
    // Programmable pipeline (gpu::pipe; nullptr = gpu-srv software fallback). Memory offsets are
    // relative to `pixels` like all other hooks; gpu-srv has validated every range in the state.
    gpu::pipe::Shader* (*pipe_shader_create)(FbDev* self, const gpu::shader::Module& ir) = nullptr;
    void (*pipe_shader_destroy)(FbDev* self, gpu::pipe::Shader* sh) = nullptr;
    bool (*pipe_draw)(FbDev* self, gpu::pipe::State& st, const gpu::pipe::Draw& draw) = nullptr;
    bool (*pipe_clear)(FbDev* self, gpu::pipe::State& st, const gpu::pipe::Clear& clear) = nullptr;
    // Writes and copies ordered with previously submitted GPU work.
    bool (*pipe_write)(FbDev* self, uint64_t dst, const void* data, uint32_t bytes) = nullptr;
    bool (*pipe_copy)(FbDev* self, uint64_t dst, uint64_t src, uint64_t bytes) = nullptr;
    // Scaled, format-converting color blit; rects are validated against the surfaces.
    bool (*pipe_blit)(FbDev* self, const gpu::pipe::Surface& dst, const gpu::pipe::Rect& dr,
                      const gpu::pipe::Surface& src, const gpu::pipe::Rect& sr, abi::PipeFilter filter) = nullptr;
    // Driver texture layout; nullptr = gpu::pipe linear layout written by gpu-srv.
    uint64_t (*pipe_tex_size)(FbDev* self, const gpu::pipe::Texture& tex) = nullptr;
    bool (*pipe_tex_write)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, uint32_t layer,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* data) = nullptr;
    // Optional hardware mouse cursor hooks (64x64 ARGB8888; nullptr = built-in arrow).
    bool (*hw_cursor_set)(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) = nullptr;
    bool (*hw_cursor_move)(FbDev* self, int32_t x, int32_t y, bool visible) = nullptr;
};

FbDev* probe_boot_fb(abi::IoRing& ring);
FbDev* probe_matrox_mga_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_ati_radeon_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_r300_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_r600_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_gcn_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_fermi_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i915_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i965_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_virtio_gpu_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_bochs_vbe_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_fb(abi::IoRing& ring);

} // namespace fb
