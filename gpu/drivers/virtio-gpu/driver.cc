// VirtIO-GPU 2D/3D VirGL and hardware cursor driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/cursor.h"
#include "core/ir/ir.h"
#include "core/util/format.h"
#include "drivers/fb_drv.h"

// Native VirtIO-GPU 3D (VirGL) Driver for QEMU virtio-gpu-gl-pci / virtio-vga-gl.
// Implements VirtIO 1.0 modern PCI transport, VirGL context & 3D resources,
// TGSI vertex/fragment shaders (Gouraud + perspective-correct textured + 16-bit Z),
// batched VBO submission, and host-accelerated scanout presentation.

namespace fb {
namespace {

constexpr uint16_t kVringDescFNext  = 1u;
constexpr uint16_t kVringDescFWrite = 2u;

// VirtIO-GPU feature bits & commands (linux/virtio_gpu.h)
constexpr uint32_t kVgpuFeatVirgl = 1u << 0;

constexpr uint32_t kVgpuCmdGetDisplayInfo       = 0x0100u;
constexpr uint32_t kVgpuCmdResourceCreate2d     = 0x0101u;
constexpr uint32_t kVgpuCmdResourceUnref        = 0x0102u;
constexpr uint32_t kVgpuCmdSetScanout           = 0x0103u;
constexpr uint32_t kVgpuCmdResourceFlush        = 0x0104u;
constexpr uint32_t kVgpuCmdTransferToHost2d     = 0x0105u;
constexpr uint32_t kVgpuCmdResourceAttachBack   = 0x0106u;
constexpr uint32_t kVgpuCmdCtxCreate            = 0x0200u;
constexpr uint32_t kVgpuCmdCtxAttachResource    = 0x0202u;
constexpr uint32_t kVgpuCmdCtxDetachResource    = 0x0203u;
constexpr uint32_t kVgpuCmdResourceCreate3d     = 0x0204u;
constexpr uint32_t kVgpuCmdSubmit3d             = 0x0207u;
constexpr uint32_t kVgpuCmdUpdateCursor         = 0x0300u;
constexpr uint32_t kVgpuCmdMoveCursor           = 0x0301u;
constexpr uint32_t kVgpuFmtB8G8R8A8Unorm2d      = 1u;

constexpr uint32_t kVgpuRespOkNoData      = 0x1100u;
constexpr uint32_t kVgpuRespOkDisplayInfo = 0x1101u;
constexpr uint32_t kVgpuResFlagY0Top      = 1u << 0;

// VirGL object types & commands (virgl_protocol.h / virgl_hw.h)
constexpr uint32_t kVirglObjBlend          = 1u;
constexpr uint32_t kVirglObjRasterizer     = 2u;
constexpr uint32_t kVirglObjDsa            = 3u;
constexpr uint32_t kVirglObjShader         = 4u;
constexpr uint32_t kVirglObjVertexElements = 5u;
constexpr uint32_t kVirglObjSamplerView    = 6u;
constexpr uint32_t kVirglObjSamplerState   = 7u;
constexpr uint32_t kVirglObjSurface        = 8u;

constexpr uint32_t kVirglCcmdCreateObject        = 1u;
constexpr uint32_t kVirglCcmdBindObject          = 2u;
constexpr uint32_t kVirglCcmdDestroyObject       = 3u;
constexpr uint32_t kVirglCcmdSetViewportState    = 4u;
constexpr uint32_t kVirglCcmdSetFramebufferState = 5u;
constexpr uint32_t kVirglCcmdSetVertexBuffers    = 6u;
constexpr uint32_t kVirglCcmdClear               = 7u;
constexpr uint32_t kVirglCcmdDrawVbo             = 8u;
constexpr uint32_t kVirglCcmdResourceInlineWrite = 9u;
constexpr uint32_t kVirglCcmdSetSamplerViews     = 10u;
constexpr uint32_t kVirglCcmdSetScissorState     = 15u;
constexpr uint32_t kVirglCcmdBindSamplerStates   = 18u;
constexpr uint32_t kVirglCcmdBindShader          = 31u;

constexpr uint32_t kVirglFmtB8G8R8A8Unorm     = gpu::core::format_info(gpu::core::PixelFormat::kB8G8R8A8Unorm).virgl_fmt;
constexpr uint32_t kVirglFmtB8G8R8X8Unorm     = gpu::core::format_info(gpu::core::PixelFormat::kB8G8R8X8Unorm).virgl_fmt;
constexpr uint32_t kVirglFmtZ16Unorm          = gpu::core::format_info(gpu::core::PixelFormat::kZ16Unorm).virgl_fmt;
constexpr uint32_t kVirglFmtR32G32B32A32Float = gpu::core::format_info(gpu::core::PixelFormat::kR32G32B32A32Float).virgl_fmt;
constexpr uint32_t kVirglFmtR8Unorm           = gpu::core::format_info(gpu::core::PixelFormat::kR8Unorm).virgl_fmt;

constexpr uint32_t kVirglBindDepthStencil  = 1u << 0;
constexpr uint32_t kVirglBindRenderTarget  = 1u << 1;
constexpr uint32_t kVirglBindSamplerView   = 1u << 3;
constexpr uint32_t kVirglBindVertexBuffer  = 1u << 4;
constexpr uint32_t kVirglBindDisplayTarget = 1u << 7;
constexpr uint32_t kVirglBindScanout       = 1u << 18;

constexpr uint32_t kPipeBuffer        = 0u;
constexpr uint32_t kPipeTexture2d     = 2u;
constexpr uint32_t kPipePrimTriangles = 4u;
constexpr uint32_t kPipeShaderVertex  = 0u;
constexpr uint32_t kPipeShaderFrag    = 1u;
constexpr uint32_t kPipeFuncLess      = 1u;
constexpr uint32_t kPipeClearDepth    = 1u << 0;
constexpr uint32_t kPipeClearColor0   = 1u << 2;

constexpr uint32_t kCtxId        = 1u;
constexpr uint32_t kResFront     = 1u;
constexpr uint32_t kResBack      = 2u;
constexpr uint32_t kResDepth     = 3u;
constexpr uint32_t kResVbo       = 4u;
constexpr uint32_t kResCursor    = 5u;
constexpr uint32_t kResTexBase   = 8u;
#if __SIZEOF_POINTER__ == 8
constexpr uint32_t kMaxVirglTex  = 512u;
#else
constexpr uint32_t kMaxVirglTex  = 32u;
#endif

constexpr uint32_t kSurfFront    = 1u;
constexpr uint32_t kSurfBack     = 2u;
constexpr uint32_t kSurfDepth    = 3u;
constexpr uint32_t kObjBlend     = 4u;
constexpr uint32_t kObjRs        = 5u;
constexpr uint32_t kObjDsaNoZ    = 6u;
constexpr uint32_t kObjDsaZW     = 7u;
constexpr uint32_t kObjDsaZNoW   = 8u;
constexpr uint32_t kObjVe        = 9u;
constexpr uint32_t kObjVs        = 10u;
constexpr uint32_t kObjFsGouraud = 11u;
constexpr uint32_t kObjFsTex     = 12u;
constexpr uint32_t kObjSamp          = 13u;
constexpr uint32_t kObjBlendAlpha    = 15u;
constexpr uint32_t kObjBlendAdd      = 16u;
constexpr uint32_t kObjRsScissor     = 17u;
constexpr uint32_t kObjBlendMul      = 18u;
constexpr uint32_t kObjDsaZWLeq       = 19u;
constexpr uint32_t kObjDsaZNoWLeq     = 20u;
constexpr uint32_t kObjBlendMul2x     = 21u;
constexpr uint32_t kObjUserShaderBase = 32u;
constexpr uint32_t kMaxUserShaders    = 16u;
constexpr uint32_t kObjSviewBase      = 64u;

constexpr uint32_t kVboMaxVerts  = 192u; // 64 triangles per batch (192 * 48 = 9216 bytes)

inline constexpr uint32_t virgl_cmd0(uint32_t cmd, uint32_t obj, uint32_t len) {
    return (cmd & 0xFFu) | ((obj & 0xFFu) << 8) | ((len & 0xFFFFu) << 16);
}

inline uint32_t f32_bits(float v) {
    union { float f; uint32_t u; } x;
    x.f = v;
    return x.u;
}

struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtqUsedElem {
    uint32_t id;
    uint32_t len;
};

struct VgpuCtrlHdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  pad[3];
};

struct VgpuRect {
    uint32_t x, y, width, height;
};

struct VgpuDisplayOne {
    VgpuRect r;
    uint32_t enabled, flags;
};

struct VgpuRespDisplayInfo {
    VgpuCtrlHdr    hdr;
    VgpuDisplayOne pmodes[16];
};

struct VgpuSetScanout {
    VgpuCtrlHdr hdr;
    VgpuRect    r;
    uint32_t    scanout_id, resource_id;
};

struct VgpuResourceFlush {
    VgpuCtrlHdr hdr;
    VgpuRect    r;
    uint32_t    resource_id, pad;
};

struct VgpuCtxCreate {
    VgpuCtrlHdr hdr;
    uint32_t    nlen, context_init;
    char        debug_name[64];
};

struct VgpuCtxResource {
    VgpuCtrlHdr hdr;
    uint32_t    resource_id, pad;
};

struct VgpuResourceUnref {
    VgpuCtrlHdr hdr;
    uint32_t    resource_id, pad;
};

struct VgpuResourceCreate3d {
    VgpuCtrlHdr hdr;
    uint32_t    resource_id, target, format, bind;
    uint32_t    width, height, depth, array_size;
    uint32_t    last_level, nr_samples, flags, pad;
};

struct VgpuCmdSubmit3d {
    VgpuCtrlHdr hdr;
    uint32_t    size, pad;
};

struct VgpuResourceCreate2d {
    VgpuCtrlHdr hdr;
    uint32_t    resource_id, format, width, height;
};

struct VgpuMemEntry {
    uint64_t addr;
    uint32_t length, padding;
};

struct VgpuResourceAttachBacking {
    VgpuCtrlHdr  hdr;
    uint32_t     resource_id, nr_entries;
    VgpuMemEntry entry;
};

struct VgpuTransferToHost2d {
    VgpuCtrlHdr hdr;
    VgpuRect    r;
    uint64_t    offset;
    uint32_t    resource_id, padding;
};

struct VgpuCursorPos {
    uint32_t scanout_id, x, y, padding;
};

struct VgpuUpdateCursor {
    VgpuCtrlHdr   hdr;
    VgpuCursorPos pos;
    uint32_t      resource_id, hot_x, hot_y, padding;
};

struct VirglVertex {
    float x, y, z, w;
    float r, g, b, a;
    float u, v, s2, s3;
};
static_assert(sizeof(VirglVertex) == 48, "VirglVertex must be 48 bytes");

inline uint8_t  r8(uintptr_t a)  { return *reinterpret_cast<volatile uint8_t*>(a); }
inline uint16_t r16(uintptr_t a) { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(a)); }
inline uint32_t r32(uintptr_t a) { return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(a)); }
inline void w8(uintptr_t a, uint8_t v)   { *reinterpret_cast<volatile uint8_t*>(a) = v; }
inline void w16(uintptr_t a, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(a) = abi::cpu_to_le16(v); }
inline void w32(uintptr_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(a) = abi::cpu_to_le32(v); }
inline void mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

uintptr_t vgpu_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010001B0000ULL;
#else
    return 0x101B0000U;
#endif
}

uintptr_t vgpu_cursor_dma_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010001A0000ULL;
#else
    return 0x101A0000U;
#endif
}

struct VirglTexSlot {
    bool     used = false;
    uint32_t vram_off = 0u, w = 0u, h = 0u, res_id = 0u, sview_id = 0u;
};

struct VirtioGpuDev {
    FbDev     base;
    uintptr_t cfg = 0, notify = 0, isr = 0, dma_va = 0;
    uint64_t  dma_pa = 0;
    uint16_t  qsz = 16, avail_idx = 0, last_used_idx = 0;
    // Cursor queue (virtqueue 1) + 64x64 BGRA DMA backing
    uintptr_t cur_notify = 0, cur_dma_va = 0;
    uint64_t  cur_dma_pa = 0;
    uint16_t  cur_qsz = 0, cur_avail_idx = 0, cur_last_used_idx = 0;
    bool      cur_res_created = false;
    uint32_t  cur_hot_x = 0, cur_hot_y = 0;
    VirglTexSlot tex_slots[kMaxVirglTex]{};
    uint32_t  bound_sview = 0u;
    uint32_t  bound_cbuf = 0, bound_fs = 0, bound_dsa = 0;
    uint32_t  bound_blend = 0, bound_rs = 0;
    uint32_t  user_fs = 0;
    bool      depth_leq = false;
    bool      user_shader_created[kMaxUserShaders]{};
    bool      bound_zbuf = false;

    // Batched VirGL command buffer & vertex buffer
    uint32_t    cb[3072];
    uint32_t    cb_len = 0;
    VirglVertex verts[kVboMaxVerts];
    uint32_t    vtx_cnt = 0;
    uint32_t    batch_cbuf = 0, batch_fs = 0, batch_dsa = 0;
    bool        batch_zbuf = false;
};

VirtioGpuDev g_vgpu{};

constexpr uint32_t kOffDesc  = 0x0000u;
constexpr uint32_t kOffAvail = 0x0200u;
constexpr uint32_t kOffUsed  = 0x0300u;
constexpr uint32_t kOffResp  = 0x0400u;
constexpr uint32_t kOffCmd   = 0x0800u;
constexpr uint32_t kMaxCmdBytes = 0x3800u; // 14 KiB

bool vgpu_drain_ctrlq(VirtioGpuDev* d) {
    if (d->last_used_idx == d->avail_idx) return true;
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffUsed + 2u);
    for (uint32_t spin = 0; spin < 40000000u; ++spin) {
        mb();
        if (abi::le16_to_cpu(*used_idx_ptr) == d->avail_idx) {
            d->last_used_idx = d->avail_idx;
            return true;
        }
    }
    return false;
}

bool vgpu_send_cmd(VirtioGpuDev* d, const void* req, uint32_t req_len, void* resp, uint32_t resp_len) {
    if (req_len > kMaxCmdBytes || resp_len > 0x400u) return false;
    if (!vgpu_drain_ctrlq(d)) return false;
    auto* cmd_dst = reinterpret_cast<uint8_t*>(d->dma_va + kOffCmd);
    const auto* req_src = reinterpret_cast<const uint8_t*>(req);
    for (uint32_t i = 0; i < req_len; ++i) cmd_dst[i] = req_src[i];
    auto* resp_dst = reinterpret_cast<uint8_t*>(d->dma_va + kOffResp);
    for (uint32_t i = 0; i < resp_len; ++i) resp_dst[i] = 0;

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + kOffDesc);
    desc[0].addr  = abi::cpu_to_le64(d->dma_pa + kOffCmd);
    desc[0].len   = abi::cpu_to_le32(req_len);
    desc[0].flags = abi::cpu_to_le16(kVringDescFNext);
    desc[0].next  = abi::cpu_to_le16(1u);

    desc[1].addr  = abi::cpu_to_le64(d->dma_pa + kOffResp);
    desc[1].len   = abi::cpu_to_le32(resp_len);
    desc[1].flags = abi::cpu_to_le16(kVringDescFWrite);
    desc[1].next  = 0;

    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffAvail + 2u);
    auto* avail_ring    = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffAvail + 4u);
    auto* used_idx_ptr  = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffUsed + 2u);

    avail_ring[d->avail_idx % d->qsz] = 0;
    ++d->avail_idx;
    mb();
    *avail_idx_ptr = abi::cpu_to_le16(d->avail_idx);
    mb();
    w16(d->notify, 0);

    for (uint32_t spin = 0; spin < 40000000u; ++spin) {
        mb();
        if (abi::le16_to_cpu(*used_idx_ptr) == d->avail_idx) {
            d->last_used_idx = d->avail_idx;
            if (resp && resp_len > 0) {
                auto* out = reinterpret_cast<uint8_t*>(resp);
                for (uint32_t i = 0; i < resp_len; ++i) out[i] = resp_dst[i];
            }
            return true;
        }
    }
    return false;
}

bool vgpu_submit_cb(VirtioGpuDev* d) {
    if (d->cb_len == 0) return true;
    const uint32_t payload_bytes = d->cb_len * 4u;
    const uint32_t total_bytes = static_cast<uint32_t>(sizeof(VgpuCmdSubmit3d)) + payload_bytes;
    if (total_bytes > kMaxCmdBytes) {
        d->cb_len = 0;
        return false;
    }
    if (!vgpu_drain_ctrlq(d)) {
        d->cb_len = 0;
        return false;
    }

    auto* hdr = reinterpret_cast<VgpuCmdSubmit3d*>(d->dma_va + kOffCmd);
    *hdr = VgpuCmdSubmit3d{};
    hdr->hdr.type   = abi::cpu_to_le32(kVgpuCmdSubmit3d);
    hdr->hdr.ctx_id = abi::cpu_to_le32(kCtxId);
    hdr->size       = abi::cpu_to_le32(payload_bytes);

    auto* dst = reinterpret_cast<uint32_t*>(d->dma_va + kOffCmd + sizeof(VgpuCmdSubmit3d));
    for (uint32_t i = 0; i < d->cb_len; ++i) dst[i] = abi::cpu_to_le32(d->cb[i]);
    d->cb_len = 0;

    auto* resp_dst = reinterpret_cast<uint8_t*>(d->dma_va + kOffResp);
    for (uint32_t i = 0; i < sizeof(VgpuCtrlHdr); ++i) resp_dst[i] = 0;

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + kOffDesc);
    desc[0].addr  = abi::cpu_to_le64(d->dma_pa + kOffCmd);
    desc[0].len   = abi::cpu_to_le32(total_bytes);
    desc[0].flags = abi::cpu_to_le16(kVringDescFNext);
    desc[0].next  = abi::cpu_to_le16(1u);

    desc[1].addr  = abi::cpu_to_le64(d->dma_pa + kOffResp);
    desc[1].len   = abi::cpu_to_le32(sizeof(VgpuCtrlHdr));
    desc[1].flags = abi::cpu_to_le16(kVringDescFWrite);
    desc[1].next  = 0;

    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffAvail + 2u);
    auto* avail_ring    = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffAvail + 4u);
    auto* used_idx_ptr  = reinterpret_cast<volatile uint16_t*>(d->dma_va + kOffUsed + 2u);

    avail_ring[d->avail_idx % d->qsz] = 0;
    ++d->avail_idx;
    mb();
    *avail_idx_ptr = abi::cpu_to_le16(d->avail_idx);
    mb();
    w16(d->notify, 0);

    for (uint32_t spin = 0; spin < 40000000u; ++spin) {
        mb();
        if (abi::le16_to_cpu(*used_idx_ptr) == d->avail_idx) {
            d->last_used_idx = d->avail_idx;
            const auto* rh = reinterpret_cast<const VgpuCtrlHdr*>(resp_dst);
            return abi::le32_to_cpu(rh->type) == kVgpuRespOkNoData;
        }
    }
    return false;
}

inline void cb_reserve(VirtioGpuDev* d, uint32_t need) {
    if (d->cb_len + need > sizeof(d->cb) / sizeof(d->cb[0])) {
        vgpu_submit_cb(d);
    }
}

inline void cb_push(VirtioGpuDev* d, uint32_t v) {
    if (d->cb_len < sizeof(d->cb) / sizeof(d->cb[0])) d->cb[d->cb_len++] = v;
}

void emit_set_fb(VirtioGpuDev* d, uint32_t csurf, bool with_z) {
    if (d->bound_cbuf == csurf && d->bound_zbuf == with_z) return;
    cb_reserve(d, 4u);
    cb_push(d, virgl_cmd0(kVirglCcmdSetFramebufferState, 0u, 3u));
    cb_push(d, 1u); // nr_cbufs
    cb_push(d, with_z ? kSurfDepth : 0u);
    cb_push(d, csurf);
    d->bound_cbuf = csurf;
    d->bound_zbuf = with_z;
}

void emit_bind_fs(VirtioGpuDev* d, uint32_t fs_handle) {
    if (d->bound_fs == fs_handle) return;
    cb_reserve(d, 3u);
    cb_push(d, virgl_cmd0(kVirglCcmdBindShader, 0u, 2u));
    cb_push(d, fs_handle);
    cb_push(d, kPipeShaderFrag);
    d->bound_fs = fs_handle;
}

void emit_bind_dsa(VirtioGpuDev* d, uint32_t dsa_handle) {
    if (d->bound_dsa == dsa_handle) return;
    cb_reserve(d, 2u);
    cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjDsa, 1u));
    cb_push(d, dsa_handle);
    d->bound_dsa = dsa_handle;
}

void emit_create_shader(VirtioGpuDev* d, uint32_t handle, uint32_t type, const char* tgsi) {
    uint32_t slen = 0;
    while (tgsi[slen] != '\0') ++slen;
    ++slen; // include NUL terminator
    const uint32_t str_dwords = (slen + 3u) / 4u;
    const uint32_t pkt_len = 5u + str_dwords;
    cb_reserve(d, pkt_len + 1u);
    cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjShader, pkt_len));
    cb_push(d, handle);
    cb_push(d, type);
    cb_push(d, slen); // VIRGL_OBJ_SHADER_OFFSET_VAL(slen)
    cb_push(d, 64u);  // num_tokens hint
    cb_push(d, 0u);   // so_num_outputs = 0
    for (uint32_t i = 0; i < str_dwords; ++i) {
        uint32_t w = 0;
        for (uint32_t b = 0; b < 4u; ++b) {
            const uint32_t idx = i * 4u + b;
            const uint8_t ch = (idx < slen) ? static_cast<uint8_t>(tgsi[idx]) : 0u;
            w |= static_cast<uint32_t>(ch) << (b * 8u);
        }
        cb_push(d, w);
    }
}

void vgpu_flush_verts(VirtioGpuDev* d) {
    if (d->vtx_cnt == 0) return;
    emit_set_fb(d, d->batch_cbuf, d->batch_zbuf);
    emit_bind_fs(d, d->batch_fs);
    emit_bind_dsa(d, d->batch_dsa);

    const uint32_t vbytes = d->vtx_cnt * static_cast<uint32_t>(sizeof(VirglVertex));
    const uint32_t vdwords = vbytes / 4u;

    // Upload vertices inline to host VBO resource (res 4), then draw triangles.
    cb_reserve(d, 12u + vdwords + 13u);
    cb_push(d, virgl_cmd0(kVirglCcmdResourceInlineWrite, 0u, 11u + vdwords));
    cb_push(d, kResVbo);
    cb_push(d, 0u); // level
    cb_push(d, 0u); // usage
    cb_push(d, 0u); // stride
    cb_push(d, 0u); // layer_stride
    cb_push(d, 0u); // x
    cb_push(d, 0u); // y
    cb_push(d, 0u); // z
    cb_push(d, vbytes); // w
    cb_push(d, 1u); // h
    cb_push(d, 1u); // d
    const auto* vwords = reinterpret_cast<const uint32_t*>(d->verts);
    for (uint32_t i = 0; i < vdwords; ++i) cb_push(d, vwords[i]);

    cb_push(d, virgl_cmd0(kVirglCcmdDrawVbo, 0u, 12u));
    cb_push(d, 0u);                 // start
    cb_push(d, d->vtx_cnt);         // count
    cb_push(d, kPipePrimTriangles); // mode
    cb_push(d, 0u);                 // indexed
    cb_push(d, 1u);                 // instance_count
    cb_push(d, 0u);                 // index_bias
    cb_push(d, 0u);                 // start_instance
    cb_push(d, 0u);                 // primitive_restart
    cb_push(d, 0u);                 // restart_index
    cb_push(d, 0u);                 // min_index
    cb_push(d, d->vtx_cnt - 1u);    // max_index
    cb_push(d, 0u);                 // count_from_so

    d->vtx_cnt = 0;
}

bool vgpu_create_res_3d(VirtioGpuDev* d, uint32_t res_id, uint32_t target, uint32_t fmt,
                        uint32_t bind, uint32_t w, uint32_t h, uint32_t flags) {
    VgpuResourceCreate3d cr{};
    cr.hdr.type   = abi::cpu_to_le32(kVgpuCmdResourceCreate3d);
    cr.resource_id = abi::cpu_to_le32(res_id);
    cr.target     = abi::cpu_to_le32(target);
    cr.format     = abi::cpu_to_le32(fmt);
    cr.bind       = abi::cpu_to_le32(bind);
    cr.width      = abi::cpu_to_le32(w);
    cr.height     = abi::cpu_to_le32(h);
    cr.depth      = abi::cpu_to_le32(1u);
    cr.array_size = abi::cpu_to_le32(1u);
    cr.last_level = 0u;
    cr.nr_samples = 0u;
    cr.flags      = abi::cpu_to_le32(flags);
    VgpuCtrlHdr resp{};
    if (!vgpu_send_cmd(d, &cr, sizeof(cr), &resp, sizeof(resp)) ||
        abi::le32_to_cpu(resp.type) != kVgpuRespOkNoData) {
        return false;
    }

    VgpuCtxResource att{};
    att.hdr.type    = abi::cpu_to_le32(kVgpuCmdCtxAttachResource);
    att.hdr.ctx_id  = abi::cpu_to_le32(kCtxId);
    att.resource_id = abi::cpu_to_le32(res_id);
    if (!vgpu_send_cmd(d, &att, sizeof(att), &resp, sizeof(resp)) ||
        abi::le32_to_cpu(resp.type) != kVgpuRespOkNoData) {
        return false;
    }
    return true;
}

VirglTexSlot* vgpu_find_tex_slot(VirtioGpuDev* d, uint32_t vram_off, uint32_t tw, uint32_t th) {
    for (uint32_t i = 0u; i < kMaxVirglTex; ++i) {
        if (d->tex_slots[i].used && d->tex_slots[i].vram_off == vram_off &&
            d->tex_slots[i].w == tw && d->tex_slots[i].h == th) {
            return &d->tex_slots[i];
        }
    }
    return nullptr;
}

VirglTexSlot* vgpu_ensure_tex_res(VirtioGpuDev* d, uint32_t vram_off, uint32_t tw, uint32_t th) {
    if (VirglTexSlot* existing = vgpu_find_tex_slot(d, vram_off, tw, th)) return existing;
    vgpu_flush_verts(d);
    vgpu_submit_cb(d);

    uint32_t idx = kMaxVirglTex;
    for (uint32_t i = 0u; i < kMaxVirglTex; ++i) {
        if (d->tex_slots[i].used && d->tex_slots[i].vram_off == vram_off) { idx = i; break; }
    }
    if (idx == kMaxVirglTex) {
        for (uint32_t i = 0u; i < kMaxVirglTex; ++i) {
            if (!d->tex_slots[i].used) { idx = i; break; }
        }
    }
    if (idx == kMaxVirglTex) idx = 0u;

    VirglTexSlot& slot = d->tex_slots[idx];
    const uint32_t res_id = kResTexBase + idx;
    const uint32_t sview_id = kObjSviewBase + idx;
    if (slot.used) {
        cb_push(d, virgl_cmd0(kVirglCcmdDestroyObject, kVirglObjSamplerView, 1u));
        cb_push(d, sview_id);
        vgpu_submit_cb(d);
        if (d->bound_sview == sview_id) d->bound_sview = 0u;

        VgpuCtrlHdr resp{};
        VgpuCtxResource det{};
        det.hdr.type    = abi::cpu_to_le32(kVgpuCmdCtxDetachResource);
        det.hdr.ctx_id  = abi::cpu_to_le32(kCtxId);
        det.resource_id = abi::cpu_to_le32(res_id);
        vgpu_send_cmd(d, &det, sizeof(det), &resp, sizeof(resp));

        VgpuResourceUnref ur{};
        ur.hdr.type    = abi::cpu_to_le32(kVgpuCmdResourceUnref);
        ur.resource_id = abi::cpu_to_le32(res_id);
        vgpu_send_cmd(d, &ur, sizeof(ur), &resp, sizeof(resp));
        slot.used = false;
    }

    if (!vgpu_create_res_3d(d, res_id, kPipeTexture2d, kVirglFmtB8G8R8A8Unorm,
                            kVirglBindSamplerView, tw, th, 0u)) {
        return nullptr;
    }

    cb_reserve(d, 11u);
    cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjSamplerView, 6u));
    cb_push(d, sview_id);
    cb_push(d, res_id);
    cb_push(d, kVirglFmtB8G8R8A8Unorm);
    cb_push(d, 0u);
    cb_push(d, 0u);
    cb_push(d, 0u | (1u << 3) | (2u << 6) | (3u << 9));

    cb_push(d, virgl_cmd0(kVirglCcmdSetSamplerViews, 0u, 3u));
    cb_push(d, kPipeShaderFrag);
    cb_push(d, 0u);
    cb_push(d, sview_id);
    if (!vgpu_submit_cb(d)) return nullptr;

    slot = VirglTexSlot{true, vram_off, tw, th, res_id, sview_id};
    d->bound_sview = sview_id;
    return &slot;
}

inline uint32_t csurf_for_vram_off(uint32_t vram_off) {
    return (vram_off == 0u) ? kSurfFront : kSurfBack;
}

// --- FbDev hardware hooks ---

bool vgpu_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t /*pitch_px*/,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    const uint32_t csurf = csurf_for_vram_off(dst_vram_off);
    const float rf = static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
                gf = static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
                bf = static_cast<float>(rgb & 0xFFu) / 255.0f;

    if (x == 0u && y == 0u && w >= d->base.width && h >= d->base.height) {
        vgpu_flush_verts(d);
        emit_set_fb(d, csurf, false);
        cb_reserve(d, 9u);
        cb_push(d, virgl_cmd0(kVirglCcmdClear, 0u, 8u));
        cb_push(d, kPipeClearColor0);
        cb_push(d, f32_bits(rf));
        cb_push(d, f32_bits(gf));
        cb_push(d, f32_bits(bf));
        cb_push(d, f32_bits(1.0f));
        cb_push(d, 0u);
        cb_push(d, 0u);
        cb_push(d, 0u);
        return true;
    }

    // Partial rect -> 2 untextured screen-space triangles.
    const float inv_w = 2.0f / static_cast<float>(d->base.width),
                inv_h = 2.0f / static_cast<float>(d->base.height);
    const float x0 = static_cast<float>(x) * inv_w - 1.0f,
                y0 = static_cast<float>(y) * inv_h - 1.0f,
                x1 = static_cast<float>(x + w) * inv_w - 1.0f,
                y1 = static_cast<float>(y + h) * inv_h - 1.0f;
    if (d->vtx_cnt + 6u > kVboMaxVerts ||
        (d->vtx_cnt > 0 && (d->batch_cbuf != csurf || d->batch_zbuf ||
                            d->batch_fs != kObjFsGouraud || d->batch_dsa != kObjDsaNoZ))) {
        vgpu_flush_verts(d);
    }
    d->batch_cbuf = csurf;
    d->batch_zbuf = false;
    d->batch_fs   = kObjFsGouraud;
    d->batch_dsa  = kObjDsaNoZ;
    const VirglVertex v0{x0, y0, 0.0f, 1.0f, rf, gf, bf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const VirglVertex v1{x1, y0, 0.0f, 1.0f, rf, gf, bf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const VirglVertex v2{x1, y1, 0.0f, 1.0f, rf, gf, bf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    const VirglVertex v3{x0, y1, 0.0f, 1.0f, rf, gf, bf, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    d->verts[d->vtx_cnt++] = v0;
    d->verts[d->vtx_cnt++] = v1;
    d->verts[d->vtx_cnt++] = v2;
    d->verts[d->vtx_cnt++] = v0;
    d->verts[d->vtx_cnt++] = v2;
    d->verts[d->vtx_cnt++] = v3;
    return true;
}

bool vgpu_hw_clear_z16(FbDev* self, uint32_t /*z_vram_off*/, uint32_t /*pitch_px*/,
                       uint32_t /*w*/, uint32_t /*h*/, uint16_t z16) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    vgpu_flush_verts(d);
    const uint32_t csurf = d->bound_cbuf ? d->bound_cbuf : kSurfFront;
    emit_set_fb(d, csurf, true);
    union { double dv; uint32_t u[2]; } depth;
    depth.dv = static_cast<double>(z16) / 65535.0;
    cb_reserve(d, 9u);
    cb_push(d, virgl_cmd0(kVirglCcmdClear, 0u, 8u));
    cb_push(d, kPipeClearDepth);
    cb_push(d, 0u);
    cb_push(d, 0u);
    cb_push(d, 0u);
    cb_push(d, 0u);
    cb_push(d, depth.u[0]);
    cb_push(d, depth.u[1]);
    cb_push(d, 0u);
    return true;
}

bool vgpu_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint32_t* pixels) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    if (!pixels || w == 0 || h == 0) return false;
    VirglTexSlot* slot = vgpu_ensure_tex_res(d, tex_vram_off, tex_w, tex_h);
    if (!slot) return false;
    vgpu_flush_verts(d);
    const uint32_t count = w * h;
    cb_reserve(d, 12u + count);
    cb_push(d, virgl_cmd0(kVirglCcmdResourceInlineWrite, 0u, 11u + count));
    cb_push(d, slot->res_id);
    cb_push(d, 0u);     // level
    cb_push(d, 0u);     // usage
    cb_push(d, w * 4u); // stride
    cb_push(d, 0u);     // layer_stride
    cb_push(d, x);
    cb_push(d, y);
    cb_push(d, 0u);     // z
    cb_push(d, w);
    cb_push(d, h);
    cb_push(d, 1u);     // d
    for (uint32_t i = 0; i < count; ++i) cb_push(d, pixels[i]);
    return vgpu_submit_cb(d);
}

bool vgpu_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t /*pitch_px*/,
                              uint32_t z_vram_off, bool z_write,
                              int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                              int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                              int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    const uint32_t csurf = csurf_for_vram_off(dst_vram_off);
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    const uint32_t dsa = use_z
        ? (d->depth_leq ? (z_write ? kObjDsaZWLeq : kObjDsaZNoWLeq) : (z_write ? kObjDsaZW : kObjDsaZNoW))
        : kObjDsaNoZ;

    const uint32_t want_fs = d->user_fs ? d->user_fs : kObjFsGouraud;
    if (d->vtx_cnt + 3u > kVboMaxVerts ||
        (d->vtx_cnt > 0 && (d->batch_cbuf != csurf || d->batch_zbuf != use_z ||
                            d->batch_fs != want_fs || d->batch_dsa != dsa))) {
        vgpu_flush_verts(d);
    }
    d->batch_cbuf = csurf;
    d->batch_zbuf = use_z;
    d->batch_fs   = want_fs;
    d->batch_dsa  = dsa;

    const float inv_w = 2.0f / static_cast<float>(d->base.width),
                inv_h = 2.0f / static_cast<float>(d->base.height);
    auto push_v = [&](int32_t x, int32_t y, int32_t z16, uint32_t rgb) {
        const float zf = (z16 < 0) ? 0.0f : ((z16 > 65535) ? 1.0f : (static_cast<float>(z16) / 65535.0f));
        const uint32_t a8 = (rgb >> 24) & 0xFFu;
        const float af = (a8 == 0u) ? 1.0f : (static_cast<float>(a8) / 255.0f);
        d->verts[d->vtx_cnt++] = VirglVertex{
            static_cast<float>(x) * inv_w - 1.0f,
            static_cast<float>(y) * inv_h - 1.0f,
            zf, 1.0f,
            static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
            static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
            static_cast<float>(rgb & 0xFFu) / 255.0f,
            af,
            0.0f, 0.0f, 0.0f, 1.0f,
        };
    };
    push_v(x0, y0, z0, rgb0);
    push_v(x1, y1, z1, rgb1);
    push_v(x2, y2, z2, rgb2);
    return true;
}

bool vgpu_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t /*pitch_px*/,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                          int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                          int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    VirglTexSlot* slot = vgpu_find_tex_slot(d, tex_vram_off, tex_w, tex_h);
    if (!slot) return false;
    if (d->bound_sview != slot->sview_id) {
        vgpu_flush_verts(d);
        cb_reserve(d, 4u);
        cb_push(d, virgl_cmd0(kVirglCcmdSetSamplerViews, 0u, 3u));
        cb_push(d, kPipeShaderFrag);
        cb_push(d, 0u);
        cb_push(d, slot->sview_id);
        d->bound_sview = slot->sview_id;
    }
    const uint32_t csurf = csurf_for_vram_off(dst_vram_off);
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    const uint32_t dsa = use_z
        ? (d->depth_leq ? (z_write ? kObjDsaZWLeq : kObjDsaZNoWLeq) : (z_write ? kObjDsaZW : kObjDsaZNoW))
        : kObjDsaNoZ;

    const uint32_t want_fs = d->user_fs ? d->user_fs : kObjFsTex;
    if (d->vtx_cnt + 3u > kVboMaxVerts ||
        (d->vtx_cnt > 0 && (d->batch_cbuf != csurf || d->batch_zbuf != use_z ||
                            d->batch_fs != want_fs || d->batch_dsa != dsa))) {
        vgpu_flush_verts(d);
    }
    d->batch_cbuf = csurf;
    d->batch_zbuf = use_z;
    d->batch_fs   = want_fs;
    d->batch_dsa  = dsa;

    const float inv_w = 2.0f / static_cast<float>(d->base.width),
                inv_h = 2.0f / static_cast<float>(d->base.height);
    auto push_v = [&](int32_t x, int32_t y, int32_t z16, uint32_t rgb, int32_t u16, int32_t v16, int32_t q16) {
        const float w_clip = (q16 > 0) ? (65536.0f / static_cast<float>(q16)) : 1.0f;
        const float xn = static_cast<float>(x) * inv_w - 1.0f,
                    yn = static_cast<float>(y) * inv_h - 1.0f,
                    zn = (z16 < 0) ? 0.0f : ((z16 > 65535) ? 1.0f : (static_cast<float>(z16) / 65535.0f));
        const uint32_t a8 = (rgb >> 24) & 0xFFu;
        const float af = (a8 == 0u) ? 1.0f : (static_cast<float>(a8) / 255.0f);
        d->verts[d->vtx_cnt++] = VirglVertex{
            xn * w_clip, yn * w_clip, zn * w_clip, w_clip,
            static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
            static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
            static_cast<float>(rgb & 0xFFu) / 255.0f,
            af,
            static_cast<float>(u16) / 65536.0f,
            static_cast<float>(v16) / 65536.0f,
            0.0f, 1.0f,
        };
    };
    push_v(x0, y0, z0, rgb0, u0, v0, q0);
    push_v(x1, y1, z1, rgb1, u1, v1, q1);
    push_v(x2, y2, z2, rgb2, u2, v2, q2);
    return true;
}

void vgpu_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    vgpu_flush_verts(d);
    d->depth_leq = ((state_flags & 32u) != 0u);
    const uint32_t want_blend = ((state_flags & 4u) != 0u)
        ? (((state_flags & 128u) != 0u)
            ? (((state_flags & (1u << 21)) != 0u) ? kObjBlendMul2x : kObjBlendMul)
            : (((state_flags & 8u) != 0u) ? kObjBlendAdd : kObjBlendAlpha))
        : kObjBlend;
    if (d->bound_blend != want_blend) {
        cb_reserve(d, 2u);
        cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjBlend, 1u));
        cb_push(d, want_blend);
        d->bound_blend = want_blend;
    }
    const bool sc_en = ((state_flags & 16u) != 0u);
    const uint32_t want_rs = sc_en ? kObjRsScissor : kObjRs;
    if (d->bound_rs != want_rs) {
        cb_reserve(d, 2u);
        cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjRasterizer, 1u));
        cb_push(d, want_rs);
        d->bound_rs = want_rs;
    }
    if (sc_en) {
        const uint32_t x0 = (sx < d->base.width) ? sx : d->base.width;
        const uint32_t y0 = (sy < d->base.height) ? sy : d->base.height;
        const uint32_t x1 = (sx + sw <= d->base.width) ? (sx + sw) : d->base.width;
        const uint32_t y1 = (sy + sh <= d->base.height) ? (sy + sh) : d->base.height;
        cb_reserve(d, 4u);
        cb_push(d, virgl_cmd0(kVirglCcmdSetScissorState, 0u, 3u));
        cb_push(d, 0u);
        cb_push(d, (x0 & 0xFFFFu) | ((y0 & 0xFFFFu) << 16));
        cb_push(d, (x1 & 0xFFFFu) | ((y1 & 0xFFFFu) << 16));
    }
}

bool vgpu_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                           const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    if (!tgsi || len == 0u || len >= 1024u || shader_id == 0u || shader_id > kMaxUserShaders) return false;
    vgpu_flush_verts(d);
    const uint32_t slot = shader_id - 1u;
    const uint32_t handle = kObjUserShaderBase + slot;
    if (d->user_shader_created[slot]) {
        cb_reserve(d, 2u);
        cb_push(d, virgl_cmd0(kVirglCcmdDestroyObject, kVirglObjShader, 1u));
        cb_push(d, handle);
        d->user_shader_created[slot] = false;
    }
    char zbuf[1024];
    for (size_t i = 0u; i < len; ++i) zbuf[i] = tgsi[i];
    zbuf[len] = '\0';
    const uint32_t ptype = (stage == 0u) ? kPipeShaderVertex : kPipeShaderFrag;
    emit_create_shader(d, handle, ptype, zbuf);
    if (!vgpu_submit_cb(d)) return false;
    d->user_shader_created[slot] = true;
    return true;
}

bool vgpu_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    vgpu_flush_verts(d);
    if (stage == 1u) {
        if (shader_id == 0u) {
            d->user_fs = 0u;
        } else if (shader_id <= kMaxUserShaders && d->user_shader_created[shader_id - 1u]) {
            d->user_fs = kObjUserShaderBase + (shader_id - 1u);
        } else {
            return false;
        }
    }
    return true;
}

bool vgpu_hw_set_scanout(FbDev* self, uint32_t vram_off, bool /*vsync*/) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    vgpu_flush_verts(d);
    vgpu_submit_cb(d);

    const uint32_t res_id = (vram_off == 0u) ? kResFront : kResBack;
    VgpuCtrlHdr resp{};

    VgpuSetScanout ss{};
    ss.hdr.type    = abi::cpu_to_le32(kVgpuCmdSetScanout);
    ss.r.width     = abi::cpu_to_le32(d->base.width);
    ss.r.height    = abi::cpu_to_le32(d->base.height);
    ss.scanout_id  = 0u;
    ss.resource_id = abi::cpu_to_le32(res_id);
    if (!vgpu_send_cmd(d, &ss, sizeof(ss), &resp, sizeof(resp))) return false;

    VgpuResourceFlush fl{};
    fl.hdr.type    = abi::cpu_to_le32(kVgpuCmdResourceFlush);
    fl.r.width     = abi::cpu_to_le32(d->base.width);
    fl.r.height    = abi::cpu_to_le32(d->base.height);
    fl.resource_id = abi::cpu_to_le32(res_id);
    return vgpu_send_cmd(d, &fl, sizeof(fl), &resp, sizeof(resp));
}

void vgpu_hw_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    vgpu_flush_verts(d);
    vgpu_submit_cb(d);
}

bool vgpu_init_virgl_pipeline(VirtioGpuDev* d) {
    const uint32_t W = d->base.width, H = d->base.height;

    // 1. Create VirGL 3D context (ctx_id = 1).
    VgpuCtxCreate cc{};
    cc.hdr.type   = abi::cpu_to_le32(kVgpuCmdCtxCreate);
    cc.hdr.ctx_id = abi::cpu_to_le32(kCtxId);
    static constexpr char kName[] = "krnl-virgl";
    cc.nlen = abi::cpu_to_le32(sizeof(kName) - 1u);
    for (size_t i = 0; i < sizeof(kName); ++i) cc.debug_name[i] = kName[i];
    VgpuCtrlHdr resp{};
    if (!vgpu_send_cmd(d, &cc, sizeof(cc), &resp, sizeof(resp)) ||
        abi::le32_to_cpu(resp.type) != kVgpuRespOkNoData) {
        return false;
    }

    // 2. Create front/back color render targets, 16-bit depth buffer, and VBO.
    const uint32_t rt_bind = kVirglBindRenderTarget | kVirglBindDisplayTarget |
                             kVirglBindScanout | kVirglBindSamplerView;
    if (!vgpu_create_res_3d(d, kResFront, kPipeTexture2d, kVirglFmtB8G8R8X8Unorm, rt_bind, W, H, kVgpuResFlagY0Top) ||
        !vgpu_create_res_3d(d, kResBack,  kPipeTexture2d, kVirglFmtB8G8R8X8Unorm, rt_bind, W, H, kVgpuResFlagY0Top) ||
        !vgpu_create_res_3d(d, kResDepth, kPipeTexture2d, kVirglFmtZ16Unorm, kVirglBindDepthStencil, W, H, kVgpuResFlagY0Top) ||
        !vgpu_create_res_3d(d, kResVbo,   kPipeBuffer,    kVirglFmtR8Unorm, kVirglBindVertexBuffer,
                            kVboMaxVerts * static_cast<uint32_t>(sizeof(VirglVertex)), 1u, 0u)) {
        return false;
    }

    // 3. Create VirGL surfaces (front, back, depth).
    auto create_surf = [&](uint32_t handle, uint32_t res_id, uint32_t fmt) {
        cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjSurface, 5u));
        cb_push(d, handle);
        cb_push(d, res_id);
        cb_push(d, fmt);
        cb_push(d, 0u); // level
        cb_push(d, 0u); // first_layer | (last_layer << 16)
    };
    create_surf(kSurfFront, kResFront, kVirglFmtB8G8R8X8Unorm);
    create_surf(kSurfBack,  kResBack,  kVirglFmtB8G8R8X8Unorm);
    create_surf(kSurfDepth, kResDepth, kVirglFmtZ16Unorm);

    // 4. Blend states: opaque, standard alpha (SRC_ALPHA, 1-SRC_ALPHA), additive (ONE, ONE).
    auto create_blend = [&](uint32_t handle, uint32_t s2_0) {
        cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjBlend, 11u));
        cb_push(d, handle);
        cb_push(d, 0u); // S0
        cb_push(d, 0u); // S1
        cb_push(d, s2_0);
        for (uint32_t i = 1; i < 8u; ++i) cb_push(d, 0u);
    };
    create_blend(kObjBlend, 0xFu << 27);
    create_blend(kObjBlendAlpha, 1u | (3u << 4) | (0x13u << 9) | (1u << 17) | (0x13u << 22) | (0xFu << 27));
    create_blend(kObjBlendAdd,   1u | (1u << 4) | (1u << 9)    | (1u << 17) | (1u << 22)    | (0xFu << 27));
    // Multiplicative blend: SRC=PIPE_BLENDFACTOR_DST_COLOR(5), DST=PIPE_BLENDFACTOR_ZERO(0x11)
    create_blend(kObjBlendMul,   1u | (5u << 4) | (0x11u << 9) | (1u << 17) | (0x11u << 22) | (0xFu << 27));
    // 2x overbright multiply: SRC=DST_COLOR(5), DST=SRC_COLOR(2) -> 2 * src * dst
    create_blend(kObjBlendMul2x, 1u | (5u << 4) | (2u << 9)    | (1u << 17) | (0x11u << 22) | (0xFu << 27));
    cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjBlend, 1u));
    cb_push(d, kObjBlend);
    d->bound_blend = kObjBlend;

    // 5. Rasterizer states: normal and scissor-enabled (bit 14 = VIRGL_OBJ_RS_S0_SCISSOR).
    auto create_rs = [&](uint32_t handle, bool scissor) {
        cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjRasterizer, 9u));
        cb_push(d, handle);
        cb_push(d, (1u << 1) | (1u << 2) | (scissor ? (1u << 14) : 0u) | (1u << 29) | (1u << 30));
        cb_push(d, f32_bits(1.0f)); // point_size
        cb_push(d, 0u);             // sprite_coord_enable
        cb_push(d, 0u);             // S3
        cb_push(d, f32_bits(1.0f)); // line_width
        cb_push(d, 0u);             // offset_units
        cb_push(d, 0u);             // offset_scale
        cb_push(d, 0u);             // offset_clamp
    };
    create_rs(kObjRs, false);
    create_rs(kObjRsScissor, true);
    cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjRasterizer, 1u));
    cb_push(d, kObjRs);
    d->bound_rs = kObjRs;

    // 6. DSA states: NoZ, Z+Write (LESS/LEQUAL), Z+NoWrite (LESS/LEQUAL).
    auto create_dsa = [&](uint32_t handle, bool en, bool wr, uint32_t func) {
        cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjDsa, 5u));
        cb_push(d, handle);
        cb_push(d, (en ? 1u : 0u) | (wr ? 2u : 0u) | (func << 2));
        cb_push(d, 0u);
        cb_push(d, 0u);
        cb_push(d, 0u);
    };
    create_dsa(kObjDsaNoZ,     false, false, kPipeFuncLess);
    create_dsa(kObjDsaZW,      true,  true,  kPipeFuncLess);
    create_dsa(kObjDsaZNoW,    true,  false, kPipeFuncLess);
    create_dsa(kObjDsaZWLeq,   true,  true,  3u); // PIPE_FUNC_LEQUAL = 3
    create_dsa(kObjDsaZNoWLeq, true,  false, 3u);
    emit_bind_dsa(d, kObjDsaNoZ);

    // 7. Vertex elements (3 x vec4 float: pos, color, uv).
    cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjVertexElements, 13u));
    cb_push(d, kObjVe);
    for (uint32_t a = 0; a < 3u; ++a) {
        cb_push(d, a * 16u);
        cb_push(d, 0u);
        cb_push(d, 0u);
        cb_push(d, kVirglFmtR32G32B32A32Float);
    }
    cb_push(d, virgl_cmd0(kVirglCcmdBindObject, kVirglObjVertexElements, 1u));
    cb_push(d, kObjVe);

    // 8. Bind vertex buffer 0 -> res 4 (stride 48).
    cb_push(d, virgl_cmd0(kVirglCcmdSetVertexBuffers, 0u, 3u));
    cb_push(d, static_cast<uint32_t>(sizeof(VirglVertex)));
    cb_push(d, 0u);
    cb_push(d, kResVbo);

    // 9. Viewport (Y_0_TOP + clip_halfz=1 -> NDC [-1..1]x[-1..1]x[0..1] to [0..W]x[0..H]x[0..1]).
    cb_push(d, virgl_cmd0(kVirglCcmdSetViewportState, 0u, 7u));
    cb_push(d, 0u); // start_slot
    cb_push(d, f32_bits(static_cast<float>(W) * 0.5f));
    cb_push(d, f32_bits(static_cast<float>(H) * 0.5f));
    cb_push(d, f32_bits(1.0f));
    cb_push(d, f32_bits(static_cast<float>(W) * 0.5f));
    cb_push(d, f32_bits(static_cast<float>(H) * 0.5f));
    cb_push(d, f32_bits(0.0f));

    // 10. Sampler state (REPEAT, NEAREST) bound to FS slot 0.
    cb_push(d, virgl_cmd0(kVirglCcmdCreateObject, kVirglObjSamplerState, 9u));
    cb_push(d, kObjSamp);
    cb_push(d, 0u); // wrap_s/t/r=REPEAT(0), min/mag=NEAREST(0)
    cb_push(d, 0u); // lod_bias
    cb_push(d, 0u); // min_lod
    cb_push(d, 0u); // max_lod
    for (uint32_t i = 0; i < 4u; ++i) cb_push(d, 0u); // border_color
    cb_push(d, virgl_cmd0(kVirglCcmdBindSamplerStates, 0u, 3u));
    cb_push(d, kPipeShaderFrag);
    cb_push(d, 0u);
    cb_push(d, kObjSamp);

    if (!vgpu_submit_cb(d)) return false;

    // 11. Compile & bind TGSI shaders via shared gpu/core/ir (GfxIr -> optimize -> emit_tgsi).
    auto compile_and_emit = [&](uint32_t handle, gpu::core::ir::ShaderStage stage,
                                const gpu::core::FixedFuncKey& key) -> bool {
        gpu::core::ir::IrModule mod{};
        if (stage == gpu::core::ir::ShaderStage::kVertex) gpu::core::ir::lower_fixed_func_vs(key, mod);
        else gpu::core::ir::lower_fixed_func_fs(key, mod);
        gpu::core::ir::optimize(mod);
        char tgsi_buf[512];
        if (gpu::core::ir::emit_tgsi(mod, tgsi_buf, sizeof(tgsi_buf)) == 0u) return false;
        const uint32_t ptype = (stage == gpu::core::ir::ShaderStage::kVertex)
                                   ? kPipeShaderVertex : kPipeShaderFrag;
        emit_create_shader(d, handle, ptype, tgsi_buf);
        return true;
    };

    const gpu::core::FixedFuncKey kVsKey{true, true, true, true};
    const gpu::core::FixedFuncKey kFsGouraudKey{true, false, false, true};
    const gpu::core::FixedFuncKey kFsTexKey{true, true, true, true};
    if (!compile_and_emit(kObjVs,        gpu::core::ir::ShaderStage::kVertex,   kVsKey) ||
        !compile_and_emit(kObjFsGouraud, gpu::core::ir::ShaderStage::kFragment, kFsGouraudKey) ||
        !compile_and_emit(kObjFsTex,     gpu::core::ir::ShaderStage::kFragment, kFsTexKey)) {
        return false;
    }
    cb_push(d, virgl_cmd0(kVirglCcmdBindShader, 0u, 2u));
    cb_push(d, kObjVs);
    cb_push(d, kPipeShaderVertex);
    emit_bind_fs(d, kObjFsGouraud);
    emit_set_fb(d, kSurfFront, false);

    if (!vgpu_submit_cb(d)) return false;

    // 12. Bind initial front scanout.
    return vgpu_hw_set_scanout(&d->base, 0u, false);
}

bool vgpu_send_cursor_cmd(VirtioGpuDev* d, const VgpuUpdateCursor& cmd) {
    if (d->cur_qsz == 0 || d->cur_dma_va == 0) return false;
    constexpr uint32_t kCurOffDesc  = 0x0000u;
    constexpr uint32_t kCurOffAvail = 0x0200u;
    constexpr uint32_t kCurOffUsed  = 0x0300u;
    constexpr uint32_t kCurOffCmd   = 0x0400u;
    auto* dst = reinterpret_cast<uint8_t*>(d->cur_dma_va + kCurOffCmd);
    const auto* src = reinterpret_cast<const uint8_t*>(&cmd);
    for (size_t i = 0; i < sizeof(cmd); ++i) dst[i] = src[i];

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->cur_dma_va + kCurOffDesc);
    desc[0].addr  = abi::cpu_to_le64(d->cur_dma_pa + kCurOffCmd);
    desc[0].len   = abi::cpu_to_le32(static_cast<uint32_t>(sizeof(cmd)));
    desc[0].flags = 0;
    desc[0].next  = 0;

    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->cur_dma_va + kCurOffAvail + 2u);
    auto* avail_ring    = reinterpret_cast<volatile uint16_t*>(d->cur_dma_va + kCurOffAvail + 4u);
    auto* used_idx_ptr  = reinterpret_cast<volatile uint16_t*>(d->cur_dma_va + kCurOffUsed + 2u);

    avail_ring[d->cur_avail_idx % d->cur_qsz] = 0;
    ++d->cur_avail_idx;
    mb();
    *avail_idx_ptr = abi::cpu_to_le16(d->cur_avail_idx);
    mb();
    w16(d->cur_notify, 1u);

    for (uint32_t spin = 0; spin < 4000000u; ++spin) {
        mb();
        if (abi::le16_to_cpu(*used_idx_ptr) != d->cur_last_used_idx) {
            ++d->cur_last_used_idx;
            return true;
        }
    }
    return false;
}

bool vgpu_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    if (!argb64x64 || d->cur_qsz == 0 || d->cur_dma_va == 0) return false;
    constexpr uint32_t kCurOffPix = 0x1000u; // 64*64*4 = 16384 bytes
    auto* pix = reinterpret_cast<uint32_t*>(d->cur_dma_va + kCurOffPix);
    for (uint32_t i = 0; i < 64u * 64u; ++i) pix[i] = abi::cpu_to_le32(argb64x64[i]);
    mb();

    if (!d->cur_res_created) {
        VgpuResourceCreate2d c2d{};
        c2d.hdr.type    = abi::cpu_to_le32(kVgpuCmdResourceCreate2d);
        c2d.resource_id = abi::cpu_to_le32(kResCursor);
        c2d.format      = abi::cpu_to_le32(kVgpuFmtB8G8R8A8Unorm2d);
        c2d.width       = abi::cpu_to_le32(64u);
        c2d.height      = abi::cpu_to_le32(64u);
        VgpuCtrlHdr resp{};
        if (!vgpu_send_cmd(d, &c2d, sizeof(c2d), &resp, sizeof(resp))) return false;

        VgpuResourceAttachBacking ab{};
        ab.hdr.type     = abi::cpu_to_le32(kVgpuCmdResourceAttachBack);
        ab.resource_id  = abi::cpu_to_le32(kResCursor);
        ab.nr_entries   = abi::cpu_to_le32(1u);
        ab.entry.addr   = abi::cpu_to_le64(d->cur_dma_pa + kCurOffPix);
        ab.entry.length = abi::cpu_to_le32(64u * 64u * 4u);
        if (!vgpu_send_cmd(d, &ab, sizeof(ab), &resp, sizeof(resp))) return false;
        d->cur_res_created = true;
    }

    VgpuTransferToHost2d xfer{};
    xfer.hdr.type    = abi::cpu_to_le32(kVgpuCmdTransferToHost2d);
    xfer.r.width     = abi::cpu_to_le32(64u);
    xfer.r.height    = abi::cpu_to_le32(64u);
    xfer.resource_id = abi::cpu_to_le32(kResCursor);
    VgpuCtrlHdr resp{};
    if (!vgpu_send_cmd(d, &xfer, sizeof(xfer), &resp, sizeof(resp))) return false;

    d->cur_hot_x = hot_x < 64u ? hot_x : 0u;
    d->cur_hot_y = hot_y < 64u ? hot_y : 0u;

    VgpuUpdateCursor uc{};
    uc.hdr.type       = abi::cpu_to_le32(kVgpuCmdUpdateCursor);
    uc.pos.scanout_id = 0;
    uc.resource_id    = abi::cpu_to_le32(kResCursor);
    uc.hot_x          = abi::cpu_to_le32(d->cur_hot_x);
    uc.hot_y          = abi::cpu_to_le32(d->cur_hot_y);
    return vgpu_send_cursor_cmd(d, uc);
}

bool vgpu_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<VirtioGpuDev*>(self);
    if (!d->cur_res_created) return false;
    const uint32_t cx = (x < 0) ? 0u : static_cast<uint32_t>(x);
    const uint32_t cy = (y < 0) ? 0u : static_cast<uint32_t>(y);
    VgpuUpdateCursor uc{};
    uc.hdr.type       = abi::cpu_to_le32(visible ? kVgpuCmdMoveCursor : kVgpuCmdUpdateCursor);
    uc.pos.scanout_id = 0;
    uc.pos.x          = abi::cpu_to_le32(cx);
    uc.pos.y          = abi::cpu_to_le32(cy);
    uc.resource_id    = abi::cpu_to_le32(visible ? kResCursor : 0u);
    uc.hot_x          = abi::cpu_to_le32(d->cur_hot_x);
    uc.hot_y          = abi::cpu_to_le32(d->cur_hot_y);
    return vgpu_send_cursor_cmd(d, uc);
}

} // namespace

FbDev* probe_virtio_gpu_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (!pinfo.virtio.valid || pinfo.mmio_va == 0) return nullptr;
    VirtioGpuDev& d = g_vgpu;
    d = VirtioGpuDev{};

    const uintptr_t bar_va = static_cast<uintptr_t>(pinfo.mmio_va);
    d.cfg    = bar_va + pinfo.virtio.common_off;
    d.isr    = bar_va + pinfo.virtio.isr_off;
    d.dma_va = vgpu_dma_va_base();

    // Allocate 16 KiB contiguous DMA for controlq + command/response buffers.
    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, d.dma_va, 16384u, 0, 130);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return nullptr;
    d.dma_pa = pa;

    // VirtIO 1.0 modern feature negotiation: require VIRTIO_F_VERSION_1 + VIRTIO_GPU_F_VIRGL.
    w8(d.cfg + 0x14, 0u); // Reset
    mb();
    w8(d.cfg + 0x14, 1u | 2u); // ACK | DRIVER
    w32(d.cfg + 0x00, 0u); // device_feature_select = 0
    const uint32_t dev_f0 = r32(d.cfg + 0x04);
    if ((dev_f0 & kVgpuFeatVirgl) == 0u) return nullptr; // Require VirGL 3D
    w32(d.cfg + 0x08, 0u); w32(d.cfg + 0x0C, kVgpuFeatVirgl);
    w32(d.cfg + 0x08, 1u); w32(d.cfg + 0x0C, 1u); // VIRTIO_F_VERSION_1
    w8(d.cfg + 0x14, 1u | 2u | 8u); // FEATURES_OK
    if ((r8(d.cfg + 0x14) & 8u) == 0u) return nullptr;

    // Set up controlq (queue 0).
    w16(d.cfg + 0x16, 0u);
    const uint16_t max_q = r16(d.cfg + 0x18);
    if (max_q < 4u) return nullptr;
    d.qsz = (max_q < 16u) ? max_q : 16u;
    w16(d.cfg + 0x18, d.qsz);
    const uint16_t noff = r16(d.cfg + 0x1E);
    d.notify = bar_va + pinfo.virtio.notify_off + static_cast<uintptr_t>(noff) * pinfo.virtio.notify_mult;

    const uint64_t desc_pa  = d.dma_pa + kOffDesc,
                   avail_pa = d.dma_pa + kOffAvail,
                   used_pa  = d.dma_pa + kOffUsed;
    w32(d.cfg + 0x20, static_cast<uint32_t>(desc_pa));
    w32(d.cfg + 0x24, static_cast<uint32_t>(desc_pa >> 32));
    w32(d.cfg + 0x28, static_cast<uint32_t>(avail_pa));
    w32(d.cfg + 0x2C, static_cast<uint32_t>(avail_pa >> 32));
    w32(d.cfg + 0x30, static_cast<uint32_t>(used_pa));
    w32(d.cfg + 0x34, static_cast<uint32_t>(used_pa >> 32));
    w16(d.cfg + 0x1C, 1u); // queue_enable

    // Set up optional cursorq (queue 1) with 20 KiB DMA (4 KiB rings + 16 KiB 64x64 BGRA backing).
    w16(d.cfg + 0x16, 1u);
    const uint16_t cur_max_q = r16(d.cfg + 0x18);
    if (cur_max_q >= 2u) {
        uint64_t cur_pa = 0;
        const uintptr_t cur_va = vgpu_cursor_dma_va();
        abi::Sqe csqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, cur_va, 20480u, 0, 132);
        csqe.aux[0] = reinterpret_cast<uintptr_t>(&cur_pa);
        if (usr::ring_call(ring, csqe) == 0 && cur_pa != 0) {
            d.cur_dma_va = cur_va;
            d.cur_dma_pa = cur_pa;
            d.cur_qsz    = (cur_max_q < 16u) ? cur_max_q : 16u;
            w16(d.cfg + 0x18, d.cur_qsz);
            const uint16_t cnoff = r16(d.cfg + 0x1E);
            d.cur_notify = bar_va + pinfo.virtio.notify_off + static_cast<uintptr_t>(cnoff) * pinfo.virtio.notify_mult;
            const uint64_t cdesc  = cur_pa + 0x0000u;
            const uint64_t cavail = cur_pa + 0x0200u;
            const uint64_t cused  = cur_pa + 0x0300u;
            w32(d.cfg + 0x20, static_cast<uint32_t>(cdesc));
            w32(d.cfg + 0x24, static_cast<uint32_t>(cdesc >> 32));
            w32(d.cfg + 0x28, static_cast<uint32_t>(cavail));
            w32(d.cfg + 0x2C, static_cast<uint32_t>(cavail >> 32));
            w32(d.cfg + 0x30, static_cast<uint32_t>(cused));
            w32(d.cfg + 0x34, static_cast<uint32_t>(cused >> 32));
            w16(d.cfg + 0x1C, 1u); // queue_enable
        }
    }

    w8(d.cfg + 0x14, 1u | 2u | 8u | 4u); // DRIVER_OK

    // Query host display dimensions.
    VgpuCtrlHdr req{};
    req.type = abi::cpu_to_le32(kVgpuCmdGetDisplayInfo);
    VgpuRespDisplayInfo dinfo{};
    uint32_t w = 640u, h = 480u;
    if (vgpu_send_cmd(&d, &req, sizeof(req), &dinfo, sizeof(dinfo)) &&
        abi::le32_to_cpu(dinfo.hdr.type) == kVgpuRespOkDisplayInfo) {
        const uint32_t dw = abi::le32_to_cpu(dinfo.pmodes[0].r.width),
                       dh = abi::le32_to_cpu(dinfo.pmodes[0].r.height);
        if (dw >= 320u && dw <= 1920u && dh >= 200u && dh <= 1200u) {
            w = dw;
            h = dh;
        }
    }

    // Lazy-map a real backing buffer matching vram_bytes so software fallbacks cannot fault.
    const size_t fb_bytes = static_cast<size_t>(w) * 4u * h;
    constexpr size_t kVgpuVramTarget = (sizeof(uintptr_t) == 8) ? (64u * 1024u * 1024u) : (16u * 1024u * 1024u);
    size_t backing_bytes = (fb_bytes + 4095u) & ~size_t(4095u);
    if (backing_bytes < kVgpuVramTarget) backing_bytes = kVgpuVramTarget;
    uint64_t backing_va = 0;
    abi::Sqe mp = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(backing_bytes),
                                abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 131);
    mp.aux[0] = reinterpret_cast<uintptr_t>(&backing_va);
    if (usr::ring_call(ring, mp) != 0 || backing_va == 0) {
        backing_bytes = (fb_bytes + 4095u) & ~size_t(4095u);
        if (backing_bytes < 4096u) backing_bytes = 4096u;
        backing_va = 0;
        abi::Sqe mp2 = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(backing_bytes),
                                     abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 131);
        mp2.aux[0] = reinterpret_cast<uintptr_t>(&backing_va);
        if (usr::ring_call(ring, mp2) != 0 || backing_va == 0) {
            return nullptr;
        }
    }

    d.base.name               = "virtio-virgl";
    d.base.hw_present         = true;
    d.base.hw_2d_accel        = true;
    d.base.hw_3d_accel        = true;
    d.base.hw_cursor          = (d.cur_qsz > 0);
    d.base.width              = w;
    d.base.height             = h;
    d.base.bpp                = 32u;
    d.base.pitch              = w * 4u;
    d.base.pixels             = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(backing_va));
    d.base.fb_bytes           = fb_bytes;
    d.base.vram_bytes         = backing_bytes;
    d.base.hw_fill_rect       = vgpu_hw_fill_rect;
    d.base.hw_clear_z16       = vgpu_hw_clear_z16;
    d.base.hw_upload_tex      = vgpu_hw_upload_tex;
    d.base.hw_draw_gouraud_tri = vgpu_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri    = vgpu_hw_draw_tex_tri;
    d.base.hw_set_3d_state    = vgpu_hw_set_3d_state;
    d.base.hw_create_shader   = vgpu_hw_create_shader;
    d.base.hw_bind_shader     = vgpu_hw_bind_shader;
    d.base.hw_set_scanout     = vgpu_hw_set_scanout;
    d.base.hw_wait_idle       = vgpu_hw_wait_idle;
    d.base.hw_cursor_set      = vgpu_hw_cursor_set;
    d.base.hw_cursor_move     = vgpu_hw_cursor_move;

    if (!vgpu_init_virgl_pipeline(&d)) return nullptr;
    return &d.base;
}

} // namespace fb
