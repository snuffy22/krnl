// RDNA device access and private VRAM. Register indices are in dwords.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "drivers/amd-rdna/rdna_cg.h"
#include "drivers/amd-rdna/rdna_gart.h"
#include "drivers/amd-rdna/rdna_queue.h"
#include "drivers/amd-rdna/rdna_gfx_ring.h"
#include "drivers/amd-rdna/rdna_graphics_cg.h"
#include "drivers/amd-rdna/rdna_regs.h"
#include "drivers/amd-rdna/rdna_discovery.h"
#include "drivers/amd-rdna/rdna_fw.h"
#include "drivers/amd-rdna/rdna_smu.h"
#include "drivers/amd-rdna/rdna_dcn.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/wc_read.h"
#include "drivers/fb_drv.h"

namespace gpu::sw { struct GeomBatch; }

namespace fb::rdna {

inline void raw_buffer(Isa isa, uint8_t* dst, uint64_t address, uint32_t bytes) {
    abi::wr_le64(dst, address);
    abi::wr_le32(dst + 8, bytes & ~3u);
    abi::wr_le32(dst + 12, raw_buffer_control(isa));
}

// Base of every pipe::Shader: compute programs (rdna_pipe.cc) and graphics
// stages with their variants (rdna_pipe3d.cc).
struct ShaderBase {
    bool graphics = false;
};

struct Device {
    FbDev base;
    Gart gart;
    Queue queue;
    GfxRing gfx;
    GraphicsShaders solid, flat, texture;
    uint32_t probe_pixel = 0, probe_z = 0;
    uint32_t render = 0, render_bytes = 0;
    uint32_t attr_ring = 0; // GFX11 attribute ring offset, kAttrRingPerSe per SE
    uint32_t draws = 0, sampled = 0, direct = 0, native_vs = 0, indexed = 0, clears = 0;
    uint32_t direct_vb = 0, direct_ib = 0;
    // pipe_draw: shader code heap (reset as a whole), draws and clears submitted
    uint32_t code = 0, code_bytes = 0, code_used = 0, code_gen = 1;
    uint32_t frame_used = 0, qpool = 0;
    gpu::Vec<uint32_t> qfree;
    bool (*wait_gfx)(Device&) = nullptr;
    uint64_t blit_vs_mc = 0, blit_ps_mc = 0, solid_vs_mc = 0, solid_ps_mc = 0;
    uint32_t blit_vs_gen = 0, blit_ps_gen = 0, solid_vs_gen = 0, solid_ps_gen = 0;
    uint32_t hw_draws = 0, hw_clears = 0, hw_blits = 0, hw_noop = 0, hw_tess_draws = 0, hw_gs_draws = 0;
    uint32_t tess_off = 0, tess_bytes = 0, tf_bytes = 0;
    bool tess_rings_dirty = true;
    uint32_t gsvs_off = 0, gsvs_bytes = 0;
    bool gs_rings_dirty = true;
    // Draw-weighted totals for native shaders, in code dwords and VGPRs.
    uint32_t shader_draws = 0, vs_dw = 0, ps_dw = 0, vs_regs = 0, ps_regs = 0;
    uint32_t negative_base_draws = 0, rewritten_indices = 0;
    uint64_t cs_invocations = 0, gs_invocations = 0, gs_prims = 0, tcs_patches = 0, tes_invocations = 0;
    uint64_t prims_generated[gpu::shader::kMaxVertexStreams]{}, prims_written[gpu::shader::kMaxVertexStreams]{};
    int64_t ia_verts_adj = 0, ia_prims_adj = 0, vs_inv_adj = 0;
    const char* graphics_info = "offline";
    bool native_msaa = true; // GFX10.3 allocation policy for new textures
    ComputeShader fill, copy, stream_cs;
    gpu::Vec<uint8_t> stream_key;
    ComputeShader depth_load[4], depth_store[4], depth_mask, depth_blit, stencil_store_cs[2];
    uint32_t depth_blit_key = 0;
    gpu::pipe::Surface cached_z{}, cached_s{};
    bool z_dirty = false, s_dirty = false;
    uint32_t s_offset = 0;
    uint32_t z_queued = 0, z_loads = 0, z_stores = 0, z_idle = 0, z_host = 0;
    uint32_t hubp = 0, boot_flip = 0, flip_timeouts = 0;
    uint64_t boot_scanout = 0;
    uint32_t arena = 0, psp_status = 0;
    abi::IoRing* ring = nullptr;
    Isa isa = Isa::kGfx103;
    Regs regs = gc103_regs();
    uint32_t addr_config = 0;
    bool addr_config_valid = false;
    Discovery ip;
    CpStarts cp_starts;
    SmuState smu;
    DcnState dcn;
    bool gc_on = true; // GC 11 registers are readable once the RLC autoload completed
    bool apu = false;  // APU PSP: SoC sOS and SMU are already running, standalone TOC
    uint32_t pc_lines = 1024; // Parameter cache lines (1024 on Navi 21/22/23, 256 on 1-SE APUs)
    uintptr_t mmio = 0, vram = 0, doorbell = 0;
    uint64_t mc = 0, physical = 0;
    uint32_t bytes = 0, doorbell_bytes = 0, floor = 0;

    // Candidates until the graphics ring and its transfer hooks are live.
    uint64_t high_start = 0, high_end = 0;

    bool high_range(uint64_t off, uint64_t size) const {
        return off >= base.high_start && off < base.high_end && size <= base.high_end - off;
    }
    // Server offsets follow VRAM. The GPU sees client pages below the framebuffer.
    uint64_t gpu_address(uint64_t absolute) const {
        if (gart.active) {
            const uint64_t relative = absolute - (reinterpret_cast<uintptr_t>(base.pixels) - vram) - gart.first;
            if (relative < Gart::bytes) return Gart::client_va + relative;
        }
        return mc + absolute;
    }
    uint64_t buffer_address(uint64_t off) const {
        return gpu_address(reinterpret_cast<uintptr_t>(base.pixels) - vram + off);
    }
    bool gpu_range(uint64_t off, uint64_t size) const {
        return (off < base.vram_bytes && size <= base.vram_bytes - off) || high_range(off, size) || gart.host(off, size);
    }

    // Only the exported CPU aperture can contain client host pointers.
    // The gap before high VRAM contains firmware and private allocations.
    bool resident(uint64_t ptr, uint64_t size) const {
        const uintptr_t start = reinterpret_cast<uintptr_t>(base.pixels);
        return start && ptr >= start && ptr - start < base.vram_bytes && size <= base.vram_bytes - (ptr - start);
    }

    // Tiling is fixed for this device. Sample it at pipe attachment so
    // all depth layout paths avoid serializing CPU writes with a PCIe read.
    void cache_addr_config() {
        addr_config = mmio_r32(mmio, regs.gb_addr_config * 4u);
        addr_config_valid = true;
    }
    uint32_t read(uint32_t dw) const {
        if (dw == regs.gb_addr_config && addr_config_valid) return addr_config;
        return mmio_r32(mmio, dw * 4u);
    }
    void write(uint32_t dw, uint32_t value) const { mmio_w32(mmio, dw * 4u, value); }
    bool wait(uint32_t dw, uint32_t mask, uint32_t value, uint32_t timeout_us) const;
    void delay(uint32_t us) const;

    // VRAM beyond the CPU-visible BAR through MM_INDEX/MM_INDEX_HI/MM_DATA.
    void vram_read(uint64_t offset, uint8_t* out, uint32_t bytes) const {
        for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
            const uint64_t at = offset + i;
            write(0, static_cast<uint32_t>(at) | 0x80000000u);
            write(6, static_cast<uint32_t>(at >> 31));
            abi::wr_le32(out + i, read(1));
        }
    }

    // HDP 6.0 has no read cache to invalidate.
    void invalidate() const {
        if (!regs.hdp_invalidate) return;
        write(regs.hdp_invalidate, 1);
        (void)read(regs.hdp_invalidate);
    }

    void flush() const {
        // Drain WC stores, then wait for NBIO's HDP memory flush (PF register, not the remapped alias).
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        write(regs.hdp_flush, 0);
        (void)read(regs.hdp_flush);
    }

    // Downwards from the visible aperture, never into scanout or the firmware carve-out.
    // Private allocations survive a failed firmware boot or a lost queue.
    uint32_t alloc(uint32_t size, uint32_t align) {
        if (!size || size > bytes || !align || (align & (align - 1))) return 0;
        // gpu-srv installs vram_take after probe. Once VRAM is exported,
        // late shader heaps and rings must share its allocator with the GART
        // and client BOs. Never fall back to the old high-water mark.
        if (gart.supported && base.vram_take) {
            const uint64_t origin = reinterpret_cast<uintptr_t>(base.pixels) - vram;
            const uint64_t pad = (0 - origin) & (align - 1u);
            uint64_t at = 0;
            if (!base.vram_take(&base, size + pad, align, at)) return 0;
            return static_cast<uint32_t>(origin + at + pad);
        }
        const uint32_t off = (bytes - size) & ~(align - 1);
        if (!off || off < floor) return 0;
        bytes = off;
        return off;
    }
};

bool patch_stream(Device& d, const gpu::pipe::State& st, const gpu::pipe::Draw& draw, const uint8_t* params,
                  uint32_t nparams, gpu::sw::GeomBatch* batch);
bool stream_draw(Device& d, const gpu::pipe::State& st, const gpu::pipe::Draw& draw, uint32_t* written);
const char* attach_compute(Device& d);
void attach_raster(Device& d);
// Read completed GPU writes through the WC aperture when available.
inline void readback(const Device& d, void* dst, const uint8_t* src, uint32_t bytes) {
#if defined(__x86_64__)
    if (d.base.hw_read_rect == wc_read_rect && !(reinterpret_cast<uintptr_t>(src) & 15u)) {
        const uint32_t n = bytes & ~15u;
        // Order streaming WC loads after the completion fence. Otherwise a
        // reused compute buffer can return lines from the preceding dispatch.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wc_copy_aligned(dst, src, n);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        dst = static_cast<uint8_t*>(dst) + n;
        src += n;
        bytes -= n;
    }
#else
    (void)d;
#endif
    __builtin_memcpy(dst, src, bytes);
}

// pipe_draw hooks with hardware-mode VRAM offsets; requires the graphics ring.
void attach_pipe3d(Device& d);
bool linearize_ms(FbDev* self, const gpu::pipe::Texture& t);
// Server-visible VRAM: the gap between the front buffer and the lowest private allocation.
void expose_vram(Device& d);
gpu::pipe::Shader* graphics_create(Device& d, const gpu::shader::Module& ir);
void graphics_destroy(gpu::pipe::Shader* sh);
// Hardware mode passes VRAM offsets relative to pixels; host addresses otherwise.
inline uint64_t host_address(const Device& d, uint64_t mem) {
    if (!d.base.pipe_draw) return mem;
    if (auto* p = d.gart.host(mem, 1)) return reinterpret_cast<uintptr_t>(p);
    return reinterpret_cast<uintptr_t>(d.base.pixels) + mem;
}

} // namespace fb::rdna
