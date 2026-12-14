// Vulkan 1.0 freestanding client implementation over /dev/drm0
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "vk/vulkan.h"
#include "abi/drm.h"
#include "abi/endian.h"
#include "common/ring_client.h"
#include "core/ir/ir.h"
#include "core/state.h"
#include "core/util/sw_tnl.h"

namespace {

using gpu::core::CompareOp;
using gpu::core::CullMode;
using gpu::core::DepthStencilState;
using gpu::core::FixedFuncKey;
using gpu::core::PixelFormat;
using gpu::core::PrimitiveTopology;
using gpu::core::RasterState;
using gpu::core::VertexAttrib;
using gpu::core::VertexLayout;
using gpu::core::ViewportState;
using gpu::core::ir::IrModule;
using gpu::core::util::ClipVertex;
using gpu::core::util::Mat4;
using gpu::core::util::ScreenTri;

uintptr_t vk_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000280000ULL;
#else
    return 0x10280000U;
#endif
}

constexpr size_t kMaxMemories   = 8;
constexpr size_t kMaxBuffers    = 8;
constexpr size_t kMaxImages     = 4;
constexpr size_t kMaxShaders    = 4;
constexpr size_t kMaxPipelines  = 4;
constexpr size_t kMaxCmdBufs    = 2;
constexpr size_t kMaxCmdEntries = 32;
constexpr size_t kMaxBatchTris  = 42;
constexpr size_t kMemArenaBytes = 64u * 1024u;

uint8_t g_mem_arena[kMemArenaBytes];
size_t  g_mem_arena_used = 0u;

} // namespace

struct VkInstance_T {
    bool active = false;
};

struct VkPhysicalDevice_T {
    bool        probed = false;
    abi::IoRing ring{};
    int32_t     drm_fd = -1, shm_id = -1;
    char*       shm_buf = nullptr;
    uint32_t    width = 0u, height = 0u, caps = 0u;
    char        driver[16]{};
};

struct VkQueue_T {
    VkDevice dev = nullptr;
};

struct VkSwapchainKHR_T {
    bool     active = false;
    VkDevice dev = nullptr;
    uint32_t width = 0u, height = 0u;
    uint32_t bo[2] = {abi::kDrmHandleScanout, abi::kDrmHandleScanout};
    uint32_t z_bo = 0u, cur_buf = 0u;
    bool     double_buf = false, vsync = false;
};

struct VkDeviceMemory_T {
    bool     active = false;
    uint8_t* ptr = nullptr;
    size_t   size = 0u;
};

struct VkBuffer_T {
    bool           active = false;
    VkDeviceSize   size = 0u;
    VkFlags        usage = 0u;
    VkDeviceMemory mem = nullptr;
    VkDeviceSize   mem_off = 0u;
};

struct VkImage_T {
    bool     active = false;
    uint32_t width = 0u, height = 0u, gem_handle = 0u;
};

struct VkShaderModule_T {
    bool     active = false;
    IrModule ir{};
    char     tgsi[1024]{};
    size_t   tgsi_len = 0u;
    uint32_t gpu_shader_id = 0u;
};

struct VkDescriptorSetLayout_T {
    bool active = false;
};

struct VkDescriptorPool_T {
    bool active = false;
};

struct VkSampler_T {
    bool                 active = false;
    VkFilter             mag_filter = VK_FILTER_NEAREST;
    VkFilter             min_filter = VK_FILTER_NEAREST;
    VkSamplerAddressMode addr_u = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerAddressMode addr_v = VK_SAMPLER_ADDRESS_MODE_REPEAT;
};

struct VkImageView_T {
    bool     active = false;
    VkImage  image = nullptr;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
};

struct VkFramebuffer_T {
    bool        active = false;
    VkImageView color_view = nullptr;
    uint32_t    width = 0u, height = 0u;
};

struct VkDescriptorSet_T {
    bool      active = false;
    VkImage   bound_image = nullptr;
    VkSampler bound_sampler = nullptr;
};

struct VkFence_T {
    bool active = false, signaled = false;
};

struct VkRenderPass_T {
    bool active = false;
    bool has_depth = false;
};

struct VkPipelineLayout_T {
    bool active = false;
};

struct VkPipeline_T {
    bool              active = false;
    PrimitiveTopology topology = PrimitiveTopology::kTriangles;
    VertexLayout      vlayout{};
    RasterState       raster{};
    DepthStencilState depth{};
    FixedFuncKey      ff_key{};
    bool              blend_en = false, blend_add = false, blend_mul = false, blend_mul2x = false;
    bool              blend_srccol = false, blend_dsta = false, color_write_none = false;
    VkShaderModule    vs = nullptr;
    VkShaderModule    fs = nullptr;
};

struct VkCommandPool_T {
    bool     active = false;
    VkDevice dev = nullptr;
};

enum class CmdKind : uint8_t {
    kBeginRenderPass = 1,
    kEndRenderPass,
    kBindPipeline,
    kBindDescriptorSet,
    kSetViewport,
    kSetScissor,
    kPushConstants,
    kBindVertexBuffer,
    kBindIndexBuffer,
    kCopyBufferToImage,
    kDraw,
    kDrawIndexed,
};

struct RecordedCmd {
    CmdKind     kind = CmdKind::kEndRenderPass;
    uint32_t    u0 = 0u, u1 = 0u, u2 = 0u, u3 = 0u;
    uint64_t    offset = 0u;
    const void* ptr = nullptr;
    const void* ptr2 = nullptr;
    float       f[16]{};
};

struct VkCommandBuffer_T {
    bool        active = false;
    bool        recording = false;
    VkDevice    dev = nullptr;
    RecordedCmd cmds[kMaxCmdEntries]{};
    size_t      cmd_count = 0u;
};

struct VkDevice_T {
    bool               active = false;
    VkPhysicalDevice   phys = nullptr;
    VkQueue_T          queue{};
    VkSwapchainKHR_T   swapchain{};
    VkRenderPass_T     render_pass{};
    VkPipelineLayout_T pipe_layout{};
    VkCommandPool_T    cmd_pool{};
    VkDeviceMemory_T   mems[kMaxMemories]{};
    VkBuffer_T         bufs[kMaxBuffers]{};
    VkImage_T          imgs[kMaxImages]{};
    VkShaderModule_T   shaders[kMaxShaders]{};
    VkPipeline_T       pipes[kMaxPipelines]{};
    VkCommandBuffer_T  cmd_bufs[kMaxCmdBufs]{};

    VkDevice_T& operator=(const VkDevice_T&) = default;
    VkDescriptorSetLayout_T desc_layout{};
    VkDescriptorPool_T      desc_pool{};
    VkDescriptorSet_T       desc_sets[4]{};
    VkFence_T               fences[4]{};
    VkSampler_T             samplers[8]{};
    VkImageView_T           views[8]{};
    VkFramebuffer_T         fbs[4]{};
    uint32_t                next_gpu_shader_id = 1u;

    uint32_t  active_rt_bo = 0u;
    uint32_t  bound_tex_gem = 0u;
    VkSampler bound_sampler = nullptr;
    uint8_t   cs[3968]{};
    size_t    cs_pos = 0u;
    ScreenTri tri_batch[kMaxBatchTris]{};
    size_t    tri_count = 0u;
    bool      batch_tex = false;
    uint32_t  batch_tex_gem = 0u;
};

namespace {

// Keep large static pools in .bss (zero-initialized at load time) so user ELF binaries stay small.
alignas(VkDevice_T) uint8_t g_dev_storage[sizeof(VkDevice_T)];
inline VkDevice_T& dev_singleton() { return *reinterpret_cast<VkDevice_T*>(g_dev_storage); }

VkInstance_T       g_inst{};
VkPhysicalDevice_T g_phys{};

bool drm_call(VkPhysicalDevice_T& p, const abi::DrmReq& req, abi::DrmResp* resp_out) {
    if (p.drm_fd < 0 || !p.shm_buf) return false;
    const auto* rb = reinterpret_cast<const uint8_t*>(&req);
    for (size_t i = 0u; i < sizeof(req); ++i) p.shm_buf[i] = static_cast<char>(rb[i]);

    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(p.drm_fd), 0, sizeof(req), 0, 201);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = static_cast<uint32_t>(p.shm_id);
    int32_t wres = abi::kErrAgain;
    while (wres == abi::kErrAgain) wres = usr::ring_call(p.ring, wr);
    if (wres < 0) return false;

    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(p.drm_fd), 0, sizeof(abi::DrmResp), 0, 202);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = static_cast<uint32_t>(p.shm_id);
    int32_t rres = abi::kErrAgain;
    while (rres == abi::kErrAgain) rres = usr::ring_call(p.ring, rd);
    if (rres < static_cast<int32_t>(sizeof(abi::DrmResp))) return false;

    if (resp_out) {
        auto* db = reinterpret_cast<uint8_t*>(resp_out);
        for (size_t i = 0u; i < sizeof(abi::DrmResp); ++i) db[i] = static_cast<uint8_t>(p.shm_buf[i]);
        return resp_out->status == 0;
    }
    return true;
}

bool drm_submit_cs(VkPhysicalDevice_T& p, const uint8_t* cs, size_t cs_bytes) {
    if (cs_bytes == 0u) return true;
    if (sizeof(abi::DrmReq) + cs_bytes > 4096u || !p.shm_buf) return false;
    abi::DrmReq req{};
    req.op = static_cast<uint32_t>(abi::DrmOp::kCsSubmit);
    req.cs_bytes = static_cast<uint32_t>(cs_bytes);
    const auto* rb = reinterpret_cast<const uint8_t*>(&req);
    for (size_t i = 0u; i < sizeof(req); ++i) p.shm_buf[i] = static_cast<char>(rb[i]);
    for (size_t i = 0u; i < cs_bytes; ++i) p.shm_buf[sizeof(req) + i] = static_cast<char>(cs[i]);

    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(p.drm_fd), 0,
                                static_cast<uint32_t>(sizeof(req) + cs_bytes), 0, 203);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = static_cast<uint32_t>(p.shm_id);
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(p.ring, wr);
    if (r < 0) return false;

    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(p.drm_fd), 0, sizeof(abi::DrmResp), 0, 204);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = static_cast<uint32_t>(p.shm_id);
    int32_t rr = abi::kErrAgain;
    while (rr == abi::kErrAgain) rr = usr::ring_call(p.ring, rd);
    return rr >= static_cast<int32_t>(sizeof(abi::DrmResp));
}

void cs_flush(VkDevice_T& d) {
    if (d.cs_pos == 0u || !d.phys) return;
    drm_submit_cs(*d.phys, d.cs, d.cs_pos);
    d.cs_pos = 0u;
}

void cs_reserve(VkDevice_T& d, size_t bytes) {
    if (d.cs_pos + bytes > sizeof(d.cs)) cs_flush(d);
}

void cs_push(VkDevice_T& d, uint32_t v) {
    abi::wr_le32(d.cs + d.cs_pos, v);
    d.cs_pos += 4u;
}

void flush_tri_batch(VkDevice_T& d) {
    if (d.tri_count == 0u) return;
    const uint32_t target = (d.active_rt_bo != 0u) ? d.active_rt_bo : d.swapchain.bo[d.swapchain.cur_buf];
    if (d.batch_tex && d.batch_tex_gem != 0u) {
        const size_t words = 4u + d.tri_count * 21u;
        cs_reserve(d, words * 4u);
        cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTexTrisZ, static_cast<uint16_t>(words)));
        cs_push(d, target);
        cs_push(d, d.batch_tex_gem);
        cs_push(d, static_cast<uint32_t>(d.tri_count));
        for (size_t i = 0u; i < d.tri_count; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v = d.tri_batch[i].v[k];
                cs_push(d, static_cast<uint32_t>(v.x));
                cs_push(d, static_cast<uint32_t>(v.y));
                cs_push(d, static_cast<uint32_t>(v.z16));
                cs_push(d, v.rgb);
                cs_push(d, static_cast<uint32_t>(v.u16));
                cs_push(d, static_cast<uint32_t>(v.v16));
                cs_push(d, static_cast<uint32_t>(v.q16));
            }
        }
    } else {
        const size_t words = 3u + d.tri_count * 12u;
        cs_reserve(d, words * 4u);
        cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTrisZ, static_cast<uint16_t>(words)));
        cs_push(d, target);
        cs_push(d, static_cast<uint32_t>(d.tri_count));
        for (size_t i = 0u; i < d.tri_count; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v = d.tri_batch[i].v[k];
                cs_push(d, static_cast<uint32_t>(v.x));
                cs_push(d, static_cast<uint32_t>(v.y));
                cs_push(d, static_cast<uint32_t>(v.z16));
                cs_push(d, v.rgb);
            }
        }
    }
    d.tri_count = 0u;
}

void push_screen_tri(VkDevice_T& d, const ScreenTri& tri, bool textured, uint32_t tex_gem) {
    if (d.tri_count > 0u && (d.batch_tex != textured || d.batch_tex_gem != tex_gem || d.tri_count >= kMaxBatchTris)) {
        flush_tri_batch(d);
    }
    d.batch_tex = textured;
    d.batch_tex_gem = tex_gem;
    d.tri_batch[d.tri_count++] = tri;
}

uint32_t pack_rgba_u32(float r, float g, float b) {
    auto ch = [](float v) -> uint32_t {
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        return static_cast<uint32_t>(v * 255.0f + 0.5f);
    };
    return (ch(r) << 16u) | (ch(g) << 8u) | ch(b);
}

void upload_texture_2d(VkDevice_T& d, VkImage_T& img, const uint32_t* pixels) {
    if (!d.phys || img.gem_handle == 0u || !pixels) return;
    flush_tri_batch(d);
    cs_flush(d);
    const uint32_t w = img.width, h = img.height;
    const uint32_t max_rows = (w <= 256u) ? (256u / w) : 1u;
    const uint32_t strip_rows = (max_rows > 0u) ? max_rows : 1u;
    for (uint32_t y = 0u; y < h; y += strip_rows) {
        const uint32_t rh = (y + strip_rows <= h) ? strip_rows : (h - y);
        const uint32_t count = w * rh;
        if (count > 256u) continue;
        uint8_t tcs[(6u + 256u) * 4u];
        abi::wr_le32(tcs + 0u,  abi::gpu_cmd_hdr(abi::GpuCmdOp::kTexUpload, static_cast<uint16_t>(6u + count)));
        abi::wr_le32(tcs + 4u,  img.gem_handle);
        abi::wr_le32(tcs + 8u,  0u);
        abi::wr_le32(tcs + 12u, y);
        abi::wr_le32(tcs + 16u, w);
        abi::wr_le32(tcs + 20u, rh);
        for (uint32_t i = 0u; i < count; ++i) {
            abi::wr_le32(tcs + 24u + i * 4u, pixels[static_cast<size_t>(y) * w + i]);
        }
        drm_submit_cs(*d.phys, tcs, (6u + count) * 4u);
    }
}

ClipVertex fetch_vertex(const uint8_t* base, const VertexLayout& vl, uint32_t idx, const Mat4& mvp) {
    float pos[3] = {0.0f, 0.0f, 0.0f};
    float col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float uv[2]  = {0.0f, 0.0f};
    const uint8_t* vptr = base + static_cast<size_t>(idx) * vl.stride;
    for (uint8_t a = 0u; a < vl.attrib_count; ++a) {
        const auto* f = reinterpret_cast<const float*>(vptr + vl.attribs[a].offset);
        if (vl.attribs[a].location == 0u) {
            pos[0] = f[0]; pos[1] = f[1]; pos[2] = f[2];
        } else if (vl.attribs[a].location == 1u) {
            col[0] = f[0]; col[1] = f[1]; col[2] = f[2];
            if (vl.attribs[a].format == PixelFormat::kR32G32B32A32Float) col[3] = f[3];
        } else if (vl.attribs[a].location == 2u) {
            uv[0] = f[0]; uv[1] = f[1];
        }
    }
    return gpu::core::util::transform_vertex(mvp, pos[0], pos[1], pos[2],
                                             col[0], col[1], col[2], uv[0], uv[1], col[3]);
}

} // namespace

VkResult vkCreateInstance(const VkInstanceCreateInfo* /*pCreateInfo*/, VkInstance* pInstance) {
    if (!pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    g_inst = VkInstance_T{};
    g_inst.active = true;
    g_phys = VkPhysicalDevice_T{};
    *pInstance = &g_inst;
    return VK_SUCCESS;
}

void vkDestroyInstance(VkInstance instance) {
    if (!instance) return;
    if (g_phys.drm_fd >= 0) {
        usr::ring_call(g_phys.ring, usr::make_sqe(abi::OpCode::kClose,
                       static_cast<uint32_t>(g_phys.drm_fd), 0, 0, 0, 205));
        g_phys.drm_fd = -1;
    }
    g_phys.probed = false;
    instance->active = false;
}

VkResult vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pDevices) {
    if (!instance || !instance->active || !pCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_phys.probed) {
        usr::ring_init(g_phys.ring);
        const int32_t shm_id = usr::ring_call(g_phys.ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 200));
        if (shm_id <= 0 ||
            usr::ring_call(g_phys.ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id),
                                                      vk_shm_va(), 4096, 0, 200)) != 0) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        g_phys.shm_id = shm_id;
        g_phys.shm_buf = reinterpret_cast<char*>(vk_shm_va());

        int32_t fd = usr::p9_open(g_phys.ring, "/dev/dri/card0", abi::kOpenRead | abi::kOpenWrite);
        while (fd == abi::kErrAgain) {
            fd = usr::p9_open(g_phys.ring, "/dev/dri/card0", abi::kOpenRead | abi::kOpenWrite);
        }
        if (fd < 0) return VK_ERROR_INITIALIZATION_FAILED;
        g_phys.drm_fd = fd;

        abi::DrmReq req{};
        req.op = static_cast<uint32_t>(abi::DrmOp::kGetResources);
        abi::DrmResp resp{};
        if (!drm_call(g_phys, req, &resp)) return VK_ERROR_INITIALIZATION_FAILED;
        g_phys.width = resp.width;
        g_phys.height = resp.height;
        g_phys.caps = resp.caps;
        for (size_t i = 0u; i < 16u; ++i) g_phys.driver[i] = resp.driver[i];
        g_phys.driver[15] = '\0';
        g_phys.probed = true;
    }

    if (!pDevices) {
        *pCount = 1u;
        return VK_SUCCESS;
    }
    if (*pCount >= 1u) {
        pDevices[0] = &g_phys;
        *pCount = 1u;
    }
    return VK_SUCCESS;
}

void vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties) {
    if (!physicalDevice || !pProperties) return;
    *pProperties = VkPhysicalDeviceProperties{};
    pProperties->apiVersion = (1u << 22u);
    pProperties->driverVersion = 1u;
    pProperties->maxImageDimension2D = 1024u;
    pProperties->screenWidth = physicalDevice->width;
    pProperties->screenHeight = physicalDevice->height;
    pProperties->hw3dSupported = ((physicalDevice->caps & abi::kDrmCap3dAccel) != 0u) ? VK_TRUE : VK_FALSE;
    pProperties->depthBufferSupported = VK_TRUE;
    for (size_t i = 0u; i < 16u; ++i) pProperties->deviceName[i] = physicalDevice->driver[i];
    pProperties->deviceName[15] = '\0';
}

VkResult vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* /*pCreateInfo*/, VkDevice* pDevice) {
    if (!physicalDevice || !physicalDevice->probed || !pDevice) return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice_T& d = dev_singleton();
    for (size_t i = 0u; i < sizeof(VkDevice_T); ++i) g_dev_storage[i] = 0u;
    d.active = true;
    d.phys = physicalDevice;
    d.queue.dev = &d;
    d.next_gpu_shader_id = 1u;
    g_mem_arena_used = 0u;
    *pDevice = &d;
    return VK_SUCCESS;
}

void vkDestroyDevice(VkDevice device) {
    if (!device || !device->active) return;
    if (device->swapchain.active) vkDestroySwapchainKHR(device, &device->swapchain);
    for (size_t i = 0u; i < kMaxImages; ++i) {
        if (device->imgs[i].active) vkDestroyImage(device, &device->imgs[i]);
    }
    device->active = false;
}

void vkGetDeviceQueue(VkDevice device, uint32_t /*queueFamilyIndex*/, uint32_t /*queueIndex*/, VkQueue* pQueue) {
    if (device && pQueue) *pQueue = &device->queue;
}

VkResult vkDeviceWaitIdle(VkDevice device) {
    if (!device || !device->active) return VK_ERROR_DEVICE_LOST;
    flush_tri_batch(*device);
    cs_flush(*device);
    return VK_SUCCESS;
}

VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, VkSwapchainKHR* pSwapchain) {
    if (!device || !device->phys || !pCreateInfo || !pSwapchain) return VK_ERROR_INITIALIZATION_FAILED;
    VkSwapchainKHR_T& sc = device->swapchain;
    sc = VkSwapchainKHR_T{};
    sc.active = true;
    sc.dev = device;
    sc.width = pCreateInfo->imageExtent.width > 0u ? pCreateInfo->imageExtent.width : device->phys->width;
    sc.height = pCreateInfo->imageExtent.height > 0u ? pCreateInfo->imageExtent.height : device->phys->height;
    sc.vsync = (pCreateInfo->vsync == VK_TRUE);
    sc.bo[0] = abi::kDrmHandleScanout;
    sc.bo[1] = abi::kDrmHandleScanout;

    abi::DrmReq gc{};
    gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    gc.flags = abi::kGemFlagScanout | abi::kGemFlagVram;
    gc.width = sc.width; gc.height = sc.height; gc.bpp = 32u;
    abi::DrmResp r0{};
    if (drm_call(*device->phys, gc, &r0) && r0.handle != 0u) {
        sc.bo[0] = r0.handle;
        sc.bo[1] = r0.handle;
        gc.flags = abi::kGemFlagVram;
        abi::DrmResp r1{};
        if (drm_call(*device->phys, gc, &r1) && r1.handle != 0u) {
            sc.bo[1] = r1.handle;
            sc.double_buf = true;
        }
    }

    abi::DrmReq zgc{};
    zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    zgc.flags = abi::kGemFlagVram | abi::kGemFlagDepth;
    zgc.width = sc.width; zgc.height = sc.height; zgc.bpp = 16u;
    abi::DrmResp zr{};
    if (drm_call(*device->phys, zgc, &zr) && zr.handle != 0u) sc.z_bo = zr.handle;

    sc.cur_buf = sc.double_buf ? 1u : 0u;
    *pSwapchain = &sc;
    return VK_SUCCESS;
}

void vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain) {
    if (!device || !device->phys || !swapchain || !swapchain->active) return;
    flush_tri_batch(*device);
    cs_flush(*device);

    abi::DrmReq pf{};
    pf.op = static_cast<uint32_t>(abi::DrmOp::kPageFlip);
    pf.handle = abi::kDrmHandleScanout;
    abi::DrmResp pfr{};
    drm_call(*device->phys, pf, &pfr);

    auto close_bo = [&](uint32_t h) {
        if (h == 0u || h == abi::kDrmHandleScanout) return;
        abi::DrmReq cl{};
        cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
        cl.handle = h;
        abi::DrmResp clr{};
        drm_call(*device->phys, cl, &clr);
    };
    close_bo(swapchain->z_bo);
    if (swapchain->double_buf) close_bo(swapchain->bo[1]);
    close_bo(swapchain->bo[0]);
    swapchain->active = false;
}

VkResult vkAcquireNextImageKHR(VkDevice /*device*/, VkSwapchainKHR swapchain, uint32_t* pImageIndex) {
    if (!swapchain || !swapchain->active || !pImageIndex) return VK_ERROR_INITIALIZATION_FAILED;
    *pImageIndex = swapchain->cur_buf;
    return VK_SUCCESS;
}

VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    if (!queue || !queue->dev || !pPresentInfo || pPresentInfo->swapchainCount == 0u) return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice_T& d = *queue->dev;
    VkSwapchainKHR sc = pPresentInfo->pSwapchains[0];
    if (!sc || !sc->active) return VK_ERROR_INITIALIZATION_FAILED;
    flush_tri_batch(d);
    cs_reserve(d, 28u);
    cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::kPresent, 7u));
    cs_push(d, sc->bo[sc->cur_buf]);
    cs_push(d, 0u);
    cs_push(d, 0u);
    cs_push(d, 0u);
    cs_push(d, 0u);
    cs_push(d, sc->vsync ? abi::kPageFlipFlagVsync : 0u);
    cs_flush(d);
    if (sc->double_buf) sc->cur_buf ^= 1u;
    return VK_SUCCESS;
}

VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo, VkBuffer* pBuffer) {
    if (!device || !pCreateInfo || !pBuffer) return VK_ERROR_INITIALIZATION_FAILED;
    for (size_t i = 0u; i < kMaxBuffers; ++i) {
        if (!device->bufs[i].active) {
            device->bufs[i] = VkBuffer_T{true, pCreateInfo->size, pCreateInfo->usage, nullptr, 0u};
            *pBuffer = &device->bufs[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyBuffer(VkDevice /*device*/, VkBuffer buffer) {
    if (buffer) buffer->active = false;
}

VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo, VkDeviceMemory* pMemory) {
    if (!device || !pAllocateInfo || !pMemory) return VK_ERROR_INITIALIZATION_FAILED;
    const size_t sz = (static_cast<size_t>(pAllocateInfo->allocationSize) + 15u) & ~size_t{15u};
    if (g_mem_arena_used + sz > kMemArenaBytes) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (size_t i = 0u; i < kMaxMemories; ++i) {
        if (!device->mems[i].active) {
            device->mems[i] = VkDeviceMemory_T{true, g_mem_arena + g_mem_arena_used, sz};
            g_mem_arena_used += sz;
            *pMemory = &device->mems[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkFreeMemory(VkDevice /*device*/, VkDeviceMemory memory) {
    if (memory) memory->active = false;
}

VkResult vkBindBufferMemory(VkDevice /*device*/, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    if (!buffer || !memory || !buffer->active || !memory->active) return VK_ERROR_INITIALIZATION_FAILED;
    buffer->mem = memory;
    buffer->mem_off = offset;
    return VK_SUCCESS;
}

VkResult vkMapMemory(VkDevice /*device*/, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize /*size*/, void** ppData) {
    if (!memory || !memory->active || !ppData || offset > memory->size) return VK_ERROR_INITIALIZATION_FAILED;
    *ppData = memory->ptr + offset;
    return VK_SUCCESS;
}

void vkUnmapMemory(VkDevice /*device*/, VkDeviceMemory /*memory*/) {}

VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo, VkImage* pImage) {
    if (!device || !device->phys || !pCreateInfo || !pImage) return VK_ERROR_INITIALIZATION_FAILED;
    for (size_t i = 0u; i < kMaxImages; ++i) {
        if (!device->imgs[i].active) {
            abi::DrmReq req{};
            req.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
            req.flags = abi::kGemFlagVram;
            req.width = pCreateInfo->extent.width;
            req.height = pCreateInfo->extent.height;
            req.bpp = 32u;
            abi::DrmResp resp{};
            if (!drm_call(*device->phys, req, &resp) || resp.handle == 0u) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            device->imgs[i] = VkImage_T{true, pCreateInfo->extent.width, pCreateInfo->extent.height, resp.handle};
            *pImage = &device->imgs[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyImage(VkDevice device, VkImage image) {
    if (!device || !device->phys || !image || !image->active) return;
    if (image->gem_handle != 0u) {
        abi::DrmReq del{};
        del.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
        del.handle = image->gem_handle;
        abi::DrmResp dr{};
        drm_call(*device->phys, del, &dr);
    }
    image->active = false;
}

VkResult vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo, VkImageView* pView) {
    if (!device || !pCreateInfo || !pView || !pCreateInfo->image) return VK_ERROR_INITIALIZATION_FAILED;
    for (size_t i = 0u; i < 8u; ++i) {
        if (!device->views[i].active) {
            device->views[i] = VkImageView_T{true, pCreateInfo->image, pCreateInfo->format};
            *pView = &device->views[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyImageView(VkDevice /*device*/, VkImageView view) {
    if (view) *view = VkImageView_T{};
}

VkResult vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo, VkSampler* pSampler) {
    if (!device || !pCreateInfo || !pSampler) return VK_ERROR_INITIALIZATION_FAILED;
    for (size_t i = 0u; i < 8u; ++i) {
        if (!device->samplers[i].active) {
            device->samplers[i] = VkSampler_T{true, pCreateInfo->magFilter, pCreateInfo->minFilter,
                                              pCreateInfo->addressModeU, pCreateInfo->addressModeV};
            *pSampler = &device->samplers[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroySampler(VkDevice /*device*/, VkSampler sampler) {
    if (sampler) *sampler = VkSampler_T{};
}

VkResult vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo, VkFramebuffer* pFramebuffer) {
    if (!device || !pCreateInfo || !pFramebuffer || pCreateInfo->attachmentCount == 0u || !pCreateInfo->pAttachments) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (size_t i = 0u; i < 4u; ++i) {
        if (!device->fbs[i].active) {
            device->fbs[i] = VkFramebuffer_T{true, pCreateInfo->pAttachments[0], pCreateInfo->width, pCreateInfo->height};
            *pFramebuffer = &device->fbs[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyFramebuffer(VkDevice /*device*/, VkFramebuffer framebuffer) {
    if (framebuffer) *framebuffer = VkFramebuffer_T{};
}

VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo, VkShaderModule* pShaderModule) {
    if (!device || !pCreateInfo || !pCreateInfo->pCode || (pCreateInfo->codeSize & 3u) != 0u || !pShaderModule) {
        return VK_ERROR_INVALID_SHADER_NV;
    }
    for (size_t i = 0u; i < kMaxShaders; ++i) {
        if (!device->shaders[i].active) {
            VkShaderModule_T& sm = device->shaders[i];
            sm = VkShaderModule_T{};
            if (!gpu::core::ir::parse_spirv(pCreateInfo->pCode, pCreateInfo->codeSize / 4u, sm.ir)) {
                return VK_ERROR_INVALID_SHADER_NV;
            }
            gpu::core::ir::optimize(sm.ir);
            sm.tgsi_len = gpu::core::ir::emit_tgsi(sm.ir, sm.tgsi, sizeof(sm.tgsi));
            if (sm.tgsi_len == 0u) return VK_ERROR_INVALID_SHADER_NV;
            sm.gpu_shader_id = 0u;
            if (sm.ir.stage == gpu::core::ir::ShaderStage::kFragment && device->phys) {
                const uint32_t gpu_id = device->next_gpu_shader_id++;
                const uint32_t twords = static_cast<uint32_t>((sm.tgsi_len + 3u) / 4u);
                flush_tri_batch(*device);
                cs_reserve(*device, (4u + twords) * 4u);
                cs_push(*device, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dCreateShader, static_cast<uint16_t>(4u + twords)));
                cs_push(*device, gpu_id);
                cs_push(*device, 1u); // fragment stage
                cs_push(*device, static_cast<uint32_t>(sm.tgsi_len));
                for (uint32_t w = 0u; w < twords; ++w) {
                    uint32_t v = 0u;
                    for (uint32_t b = 0u; b < 4u; ++b) {
                        const size_t idx = static_cast<size_t>(w) * 4u + b;
                        if (idx < sm.tgsi_len) v |= static_cast<uint32_t>(static_cast<uint8_t>(sm.tgsi[idx])) << (b * 8u);
                    }
                    cs_push(*device, v);
                }
                cs_flush(*device);
                sm.gpu_shader_id = gpu_id;
            }
            sm.active = true;
            *pShaderModule = &sm;
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyShaderModule(VkDevice /*device*/, VkShaderModule shaderModule) {
    if (shaderModule) shaderModule->active = false;
}

size_t vkGetShaderModuleTgsi(VkShaderModule shaderModule, char* out, size_t outCap) {
    if (!shaderModule || !shaderModule->active || !out || outCap == 0u) return 0u;
    const size_t n = (shaderModule->tgsi_len < outCap - 1u) ? shaderModule->tgsi_len : (outCap - 1u);
    for (size_t i = 0u; i < n; ++i) out[i] = shaderModule->tgsi[i];
    out[n] = '\0';
    return n;
}

VkResult vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo, VkRenderPass* pRenderPass) {
    if (!device || !pCreateInfo || !pRenderPass) return VK_ERROR_INITIALIZATION_FAILED;
    device->render_pass = VkRenderPass_T{true, pCreateInfo->hasDepth == VK_TRUE};
    *pRenderPass = &device->render_pass;
    return VK_SUCCESS;
}

void vkDestroyRenderPass(VkDevice /*device*/, VkRenderPass renderPass) {
    if (renderPass) renderPass->active = false;
}

VkResult vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* /*pCreateInfo*/, VkPipelineLayout* pLayout) {
    if (!device || !pLayout) return VK_ERROR_INITIALIZATION_FAILED;
    device->pipe_layout = VkPipelineLayout_T{true};
    *pLayout = &device->pipe_layout;
    return VK_SUCCESS;
}

void vkDestroyPipelineLayout(VkDevice /*device*/, VkPipelineLayout layout) {
    if (layout) layout->active = false;
}

VkResult vkCreateGraphicsPipelines(VkDevice device, uint32_t createInfoCount,
                                   const VkGraphicsPipelineCreateInfo* pCreateInfos, VkPipeline* pPipelines) {
    if (!device || !pCreateInfos || !pPipelines) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t ci = 0u; ci < createInfoCount; ++ci) {
        const VkGraphicsPipelineCreateInfo& info = pCreateInfos[ci];
        VkPipeline_T* slot = nullptr;
        for (size_t i = 0u; i < kMaxPipelines; ++i) {
            if (!device->pipes[i].active) { slot = &device->pipes[i]; break; }
        }
        if (!slot) return VK_ERROR_OUT_OF_HOST_MEMORY;
        *slot = VkPipeline_T{};
        slot->active = true;

        for (uint32_t s = 0u; s < info.stageCount; ++s) {
            if (info.pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT) {
                slot->vs = info.pStages[s].module;
            } else if (info.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
                slot->fs = info.pStages[s].module;
            }
        }
        slot->ff_key.has_color = true;
        slot->ff_key.has_tex0 = (slot->fs && slot->fs->ir.sampler_mask != 0u);
        slot->ff_key.modulate_tex = true;

        if (info.pVertexInputState) {
            if (info.pVertexInputState->vertexBindingDescriptionCount > 0u) {
                slot->vlayout.stride = info.pVertexInputState->pVertexBindingDescriptions[0].stride;
            }
            const uint32_t ac = info.pVertexInputState->vertexAttributeDescriptionCount;
            slot->vlayout.attrib_count = static_cast<uint8_t>(ac > gpu::core::kMaxVertexAttribs ? gpu::core::kMaxVertexAttribs : ac);
            for (uint8_t a = 0u; a < slot->vlayout.attrib_count; ++a) {
                const auto& src = info.pVertexInputState->pVertexAttributeDescriptions[a];
                VertexAttrib& dst = slot->vlayout.attribs[a];
                dst.location = static_cast<uint8_t>(src.location);
                dst.binding = static_cast<uint8_t>(src.binding);
                dst.offset = static_cast<uint16_t>(src.offset);
                dst.format = (src.format == VK_FORMAT_R32G32_SFLOAT)
                    ? PixelFormat::kR32G32Float
                    : (src.format == VK_FORMAT_R32G32B32_SFLOAT
                        ? PixelFormat::kR32G32B32Float
                        : PixelFormat::kR32G32B32A32Float);
            }
        }

        if (info.pInputAssemblyState) {
            if (info.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) {
                slot->topology = PrimitiveTopology::kTriangleStrip;
            } else if (info.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) {
                slot->topology = PrimitiveTopology::kTriangleFan;
            } else {
                slot->topology = PrimitiveTopology::kTriangles;
            }
        }

        if (info.pRasterizationState) {
            slot->raster.cull = (info.pRasterizationState->cullMode == VK_CULL_MODE_BACK_BIT)
                ? CullMode::kBack
                : (info.pRasterizationState->cullMode == VK_CULL_MODE_FRONT_BIT ? CullMode::kFront : CullMode::kNone);
            slot->raster.front_ccw = (info.pRasterizationState->frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE);
        }

        if (info.pDepthStencilState) {
            slot->depth.depth_test = (info.pDepthStencilState->depthTestEnable == VK_TRUE);
            slot->depth.depth_write = (info.pDepthStencilState->depthWriteEnable == VK_TRUE);
            slot->depth.depth_func = static_cast<CompareOp>(info.pDepthStencilState->depthCompareOp);
        }

        if (info.pColorBlendState && info.pColorBlendState->attachmentCount > 0u && info.pColorBlendState->pAttachments) {
            const auto& att = info.pColorBlendState->pAttachments[0];
            slot->blend_en = (att.blendEnable == VK_TRUE);
            slot->blend_add = (att.srcColorBlendFactor == VK_BLEND_FACTOR_ONE &&
                               att.dstColorBlendFactor == VK_BLEND_FACTOR_ONE);
            slot->blend_mul = (att.srcColorBlendFactor == VK_BLEND_FACTOR_DST_COLOR &&
                               att.dstColorBlendFactor == VK_BLEND_FACTOR_ZERO);
            slot->blend_mul2x = (att.srcColorBlendFactor == VK_BLEND_FACTOR_DST_COLOR &&
                                 att.dstColorBlendFactor == VK_BLEND_FACTOR_SRC_COLOR);
            slot->blend_srccol = (att.srcColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR &&
                                  att.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR);
            slot->blend_dsta = (att.srcColorBlendFactor == VK_BLEND_FACTOR_DST_ALPHA &&
                                att.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA);
            slot->color_write_none = (att.colorWriteMask == 0u);
        }

        pPipelines[ci] = slot;
    }
    return VK_SUCCESS;
}

void vkDestroyPipeline(VkDevice /*device*/, VkPipeline pipeline) {
    if (pipeline) pipeline->active = false;
}

VkResult vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* /*pCreateInfo*/, VkCommandPool* pPool) {
    if (!device || !pPool) return VK_ERROR_INITIALIZATION_FAILED;
    device->cmd_pool = VkCommandPool_T{true, device};
    *pPool = &device->cmd_pool;
    return VK_SUCCESS;
}

void vkDestroyCommandPool(VkDevice /*device*/, VkCommandPool pool) {
    if (pool) pool->active = false;
}

VkResult vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCmdBufs) {
    if (!device || !pAllocateInfo || !pCmdBufs) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t n = 0u; n < pAllocateInfo->commandBufferCount; ++n) {
        VkCommandBuffer_T* slot = nullptr;
        for (size_t i = 0u; i < kMaxCmdBufs; ++i) {
            if (!device->cmd_bufs[i].active) { slot = &device->cmd_bufs[i]; break; }
        }
        if (!slot) return VK_ERROR_OUT_OF_HOST_MEMORY;
        *slot = VkCommandBuffer_T{};
        slot->active = true;
        slot->dev = device;
        pCmdBufs[n] = slot;
    }
    return VK_SUCCESS;
}

VkResult vkBeginCommandBuffer(VkCommandBuffer cmdBuf, const VkCommandBufferBeginInfo* /*pBeginInfo*/) {
    if (!cmdBuf || !cmdBuf->active) return VK_ERROR_INITIALIZATION_FAILED;
    cmdBuf->cmd_count = 0u;
    cmdBuf->recording = true;
    return VK_SUCCESS;
}

VkResult vkEndCommandBuffer(VkCommandBuffer cmdBuf) {
    if (!cmdBuf || !cmdBuf->recording) return VK_ERROR_INITIALIZATION_FAILED;
    cmdBuf->recording = false;
    return VK_SUCCESS;
}

void vkCmdBeginRenderPass(VkCommandBuffer cmdBuf, const VkRenderPassBeginInfo* pBeginInfo, VkSubpassContents /*contents*/) {
    if (!cmdBuf || !cmdBuf->recording || !pBeginInfo || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kBeginRenderPass;
    c.ptr = pBeginInfo->renderPass;
    c.ptr2 = pBeginInfo->framebuffer;
    c.u0 = pBeginInfo->clearValueCount;
    if (pBeginInfo->clearValueCount >= 1u && pBeginInfo->pClearValues) {
        c.f[0] = pBeginInfo->pClearValues[0].color.float32[0];
        c.f[1] = pBeginInfo->pClearValues[0].color.float32[1];
        c.f[2] = pBeginInfo->pClearValues[0].color.float32[2];
    }
    c.f[3] = (pBeginInfo->clearValueCount >= 2u && pBeginInfo->pClearValues)
        ? pBeginInfo->pClearValues[1].depthStencil.depth : 1.0f;
}

void vkCmdEndRenderPass(VkCommandBuffer cmdBuf) {
    if (!cmdBuf || !cmdBuf->recording || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kEndRenderPass;
}

void vkCmdBindPipeline(VkCommandBuffer cmdBuf, VkPipelineBindPoint /*bindPoint*/, VkPipeline pipeline) {
    if (!cmdBuf || !cmdBuf->recording || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kBindPipeline;
    c.ptr = pipeline;
}

VkResult vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* /*pCreateInfo*/, VkDescriptorSetLayout* pLayout) {
    if (!device || !pLayout) return VK_ERROR_INITIALIZATION_FAILED;
    device->desc_layout.active = true;
    *pLayout = &device->desc_layout;
    return VK_SUCCESS;
}

void vkDestroyDescriptorSetLayout(VkDevice /*device*/, VkDescriptorSetLayout layout) {
    if (layout) layout->active = false;
}

VkResult vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* /*pCreateInfo*/, VkDescriptorPool* pPool) {
    if (!device || !pPool) return VK_ERROR_INITIALIZATION_FAILED;
    device->desc_pool.active = true;
    *pPool = &device->desc_pool;
    return VK_SUCCESS;
}

void vkDestroyDescriptorPool(VkDevice /*device*/, VkDescriptorPool pool) {
    if (pool) pool->active = false;
}

VkResult vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pSets) {
    if (!device || !pAllocateInfo || !pSets) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t n = 0u; n < pAllocateInfo->descriptorSetCount; ++n) {
        VkDescriptorSet_T* slot = nullptr;
        for (size_t i = 0u; i < 4u; ++i) {
            if (!device->desc_sets[i].active) { slot = &device->desc_sets[i]; break; }
        }
        if (!slot) return VK_ERROR_OUT_OF_HOST_MEMORY;
        *slot = VkDescriptorSet_T{true, nullptr, nullptr};
        pSets[n] = slot;
    }
    return VK_SUCCESS;
}

void vkUpdateDescriptorSets(VkDevice /*device*/, uint32_t writeCount, const VkWriteDescriptorSet* pWrites) {
    if (!pWrites) return;
    for (uint32_t i = 0u; i < writeCount; ++i) {
        if (pWrites[i].dstSet && pWrites[i].dstSet->active && pWrites[i].pImageInfo) {
            pWrites[i].dstSet->bound_image = pWrites[i].pImageInfo->image;
            pWrites[i].dstSet->bound_sampler = pWrites[i].pImageInfo->sampler;
        }
    }
}

VkResult vkCreateFence(VkDevice device, const VkFenceCreateInfo* /*pCreateInfo*/, VkFence* pFence) {
    if (!device || !pFence) return VK_ERROR_INITIALIZATION_FAILED;
    for (size_t i = 0u; i < 4u; ++i) {
        if (!device->fences[i].active) {
            device->fences[i] = VkFence_T{true, false};
            *pFence = &device->fences[i];
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

void vkDestroyFence(VkDevice /*device*/, VkFence fence) {
    if (fence) fence->active = false;
}

VkResult vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences, VkBool32 /*waitAll*/, uint64_t /*timeout*/) {
    if (!device || !pFences) return VK_ERROR_INITIALIZATION_FAILED;
    vkDeviceWaitIdle(device);
    for (uint32_t i = 0u; i < fenceCount; ++i) {
        if (pFences[i]) pFences[i]->signaled = true;
    }
    return VK_SUCCESS;
}

VkResult vkResetFences(VkDevice /*device*/, uint32_t fenceCount, const VkFence* pFences) {
    if (!pFences) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0u; i < fenceCount; ++i) {
        if (pFences[i]) pFences[i]->signaled = false;
    }
    return VK_SUCCESS;
}

void vkCmdBindDescriptorSets(VkCommandBuffer cmdBuf, VkPipelineBindPoint /*bindPoint*/, VkPipelineLayout /*layout*/,
                             uint32_t /*firstSet*/, uint32_t setCount, const VkDescriptorSet* pSets) {
    if (!cmdBuf || !cmdBuf->recording || setCount == 0u || !pSets || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kBindDescriptorSet;
    c.ptr = pSets[0];
}

void vkCmdSetViewport(VkCommandBuffer cmdBuf, uint32_t /*firstViewport*/, uint32_t viewportCount, const VkViewport* pViewports) {
    if (!cmdBuf || !cmdBuf->recording || viewportCount == 0u || !pViewports || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kSetViewport;
    c.f[0] = pViewports[0].x;        c.f[1] = pViewports[0].y;
    c.f[2] = pViewports[0].width;    c.f[3] = pViewports[0].height;
    c.f[4] = pViewports[0].minDepth; c.f[5] = pViewports[0].maxDepth;
}

void vkCmdSetScissor(VkCommandBuffer cmdBuf, uint32_t /*firstScissor*/, uint32_t scissorCount, const VkRect2D* pScissors) {
    if (!cmdBuf || !cmdBuf->recording || scissorCount == 0u || !pScissors || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kSetScissor;
    c.u0 = pScissors[0].offset.x > 0 ? static_cast<uint32_t>(pScissors[0].offset.x) : 0u;
    c.u1 = pScissors[0].offset.y > 0 ? static_cast<uint32_t>(pScissors[0].offset.y) : 0u;
    c.u2 = pScissors[0].extent.width;
    c.u3 = pScissors[0].extent.height;
}

void vkCmdPushConstants(VkCommandBuffer cmdBuf, VkPipelineLayout /*layout*/, VkFlags /*stageFlags*/,
                        uint32_t offset, uint32_t size, const void* pValues) {
    if (!cmdBuf || !cmdBuf->recording || !pValues || offset + size > 64u || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kPushConstants;
    c.u0 = offset;
    c.u1 = size;
    const auto* src = static_cast<const float*>(pValues);
    const uint32_t nf = size / 4u;
    for (uint32_t i = 0u; i < nf && i < 16u; ++i) c.f[i] = src[i];
}

void vkCmdBindVertexBuffers(VkCommandBuffer cmdBuf, uint32_t /*firstBinding*/, uint32_t bindingCount,
                            const VkBuffer* pBuffers, const VkDeviceSize* pOffsets) {
    if (!cmdBuf || !cmdBuf->recording || bindingCount == 0u || !pBuffers || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kBindVertexBuffer;
    c.ptr = pBuffers[0];
    c.offset = pOffsets ? pOffsets[0] : 0u;
}

void vkCmdBindIndexBuffer(VkCommandBuffer cmdBuf, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType) {
    if (!cmdBuf || !cmdBuf->recording || !buffer || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kBindIndexBuffer;
    c.ptr = buffer;
    c.offset = offset;
    c.u0 = static_cast<uint32_t>(indexType);
}

void vkCmdCopyBufferToImage(VkCommandBuffer cmdBuf, VkBuffer srcBuffer, VkImage dstImage,
                            uint32_t regionCount, const VkBufferImageCopy* pRegions) {
    if (!cmdBuf || !cmdBuf->recording || regionCount == 0u || !pRegions || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kCopyBufferToImage;
    c.ptr = srcBuffer;
    c.ptr2 = dstImage;
    c.offset = pRegions[0].bufferOffset;
}

void vkCmdDraw(VkCommandBuffer cmdBuf, uint32_t vertexCount, uint32_t /*instanceCount*/,
               uint32_t firstVertex, uint32_t /*firstInstance*/) {
    if (!cmdBuf || !cmdBuf->recording || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kDraw;
    c.u0 = vertexCount;
    c.u1 = firstVertex;
}

void vkCmdDrawIndexed(VkCommandBuffer cmdBuf, uint32_t indexCount, uint32_t /*instanceCount*/,
                      uint32_t firstIndex, int32_t vertexOffset, uint32_t /*firstInstance*/) {
    if (!cmdBuf || !cmdBuf->recording || cmdBuf->cmd_count >= kMaxCmdEntries) return;
    RecordedCmd& c = cmdBuf->cmds[cmdBuf->cmd_count++];
    c = RecordedCmd{};
    c.kind = CmdKind::kDrawIndexed;
    c.u0 = indexCount;
    c.u1 = firstIndex;
    c.u2 = static_cast<uint32_t>(vertexOffset);
}

VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    if (!queue || !queue->dev || !pSubmits) return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice_T& d = *queue->dev;

    ViewportState vp{0.0f, 0.0f, static_cast<float>(d.swapchain.width), static_cast<float>(d.swapchain.height), 0.0f, 1.0f};
    Mat4 mvp = Mat4::identity();
    const VkPipeline_T* cur_pipe = nullptr;
    const VkBuffer_T* cur_vb = nullptr;
    const VkBuffer_T* cur_ib = nullptr;
    VkDeviceSize cur_vb_off = 0u, cur_ib_off = 0u;
    VkIndexType cur_ib_type = VK_INDEX_TYPE_UINT16;
    bool scissor_en = false;

    auto emit_pipe_state = [&]() {
        if (!cur_pipe) return;
        uint32_t fl = 0u;
        if (cur_pipe->depth.depth_test && d.swapchain.z_bo != 0u) fl |= abi::k3dStateDepthTest;
        if (cur_pipe->depth.depth_write && d.swapchain.z_bo != 0u) fl |= abi::k3dStateDepthWrite;
        switch (static_cast<VkCompareOp>(cur_pipe->depth.depth_func)) {
            case VK_COMPARE_OP_LESS_OR_EQUAL:    fl |= abi::k3dStateDepthLeq; break;
            case VK_COMPARE_OP_ALWAYS:           fl |= abi::k3dStateDepthAlways; break;
            case VK_COMPARE_OP_GREATER_OR_EQUAL: fl |= abi::k3dStateDepthGeq; break;
            case VK_COMPARE_OP_GREATER:          fl |= abi::k3dStateDepthGt; break;
            case VK_COMPARE_OP_EQUAL:            fl |= abi::k3dStateDepthEq; break;
            case VK_COMPARE_OP_NOT_EQUAL:        fl |= abi::k3dStateDepthNeq; break;
            default: break;
        }
        if (cur_pipe->blend_en) {
            fl |= abi::k3dStateBlend;
            if (cur_pipe->blend_add)         fl |= abi::k3dStateBlendAdd;
            else if (cur_pipe->blend_mul)    fl |= abi::k3dStateBlendMul;
            else if (cur_pipe->blend_mul2x)  fl |= abi::k3dStateBlendMul2x;
            else if (cur_pipe->blend_srccol) fl |= abi::k3dStateBlendSrcCol;
            else if (cur_pipe->blend_dsta)   fl |= abi::k3dStateBlendDstA;
        }
        if (cur_pipe->color_write_none) fl |= abi::k3dStateNoColorWrite;
        if (scissor_en) fl |= abi::k3dStateScissor;
        if (d.bound_sampler && d.bound_sampler->active) {
            if (d.bound_sampler->min_filter == VK_FILTER_LINEAR || d.bound_sampler->mag_filter == VK_FILTER_LINEAR) {
                fl |= abi::k3dStateTexFilterLin;
            }
            if (d.bound_sampler->addr_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE)   fl |= abi::k3dStateTexClampU;
            if (d.bound_sampler->addr_u == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT) fl |= abi::k3dStateTexMirrorU;
            if (d.bound_sampler->addr_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE)   fl |= abi::k3dStateTexClampV;
            if (d.bound_sampler->addr_v == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT) fl |= abi::k3dStateTexMirrorV;
        }
        cs_reserve(d, 12u);
        cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetState, 3u));
        cs_push(d, d.swapchain.z_bo);
        cs_push(d, fl);
    };

    for (uint32_t s = 0u; s < submitCount; ++s) {
        for (uint32_t cb = 0u; cb < pSubmits[s].commandBufferCount; ++cb) {
            const VkCommandBuffer_T* cmdBuf = pSubmits[s].pCommandBuffers[cb];
            if (!cmdBuf || !cmdBuf->active) continue;
            for (size_t i = 0u; i < cmdBuf->cmd_count; ++i) {
                const RecordedCmd& c = cmdBuf->cmds[i];
                switch (c.kind) {
                case CmdKind::kCopyBufferToImage: {
                    const auto* buf = static_cast<const VkBuffer_T*>(c.ptr);
                    auto* img = const_cast<VkImage_T*>(static_cast<const VkImage_T*>(c.ptr2));
                    if (buf && buf->mem && img && img->active) {
                        const auto* px = reinterpret_cast<const uint32_t*>(buf->mem->ptr + buf->mem_off + c.offset);
                        upload_texture_2d(d, *img, px);
                        d.bound_tex_gem = img->gem_handle;
                    }
                    break;
                }
                case CmdKind::kBeginRenderPass: {
                    flush_tri_batch(d);
                    scissor_en = false;
                    d.active_rt_bo = 0u;
                    const auto* fb = static_cast<const VkFramebuffer_T*>(c.ptr2);
                    if (fb && fb->active && fb->color_view && fb->color_view->active &&
                        fb->color_view->image && fb->color_view->image->gem_handle != 0u) {
                        d.active_rt_bo = fb->color_view->image->gem_handle;
                    }
                    const uint32_t rt_bo = (d.active_rt_bo != 0u) ? d.active_rt_bo : d.swapchain.bo[d.swapchain.cur_buf];
                    const uint32_t rgb = pack_rgba_u32(c.f[0], c.f[1], c.f[2]);
                    float z = c.f[3];
                    if (z < 0.0f) z = 0.0f;
                    if (z > 1.0f) z = 1.0f;
                    const uint16_t z16 = static_cast<uint16_t>(z * 65535.0f + 0.5f);
                    cs_reserve(d, 12u);
                    cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClear, 3u));
                    cs_push(d, rt_bo);
                    cs_push(d, rgb);
                    const auto* rp = static_cast<const VkRenderPass_T*>(c.ptr);
                    if (rp && rp->has_depth && d.swapchain.z_bo != 0u) {
                        cs_reserve(d, 12u);
                        cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClearDepth, 3u));
                        cs_push(d, d.swapchain.z_bo);
                        cs_push(d, static_cast<uint32_t>(z16));
                    }
                    break;
                }
                case CmdKind::kEndRenderPass:
                    flush_tri_batch(d);
                    d.active_rt_bo = 0u;
                    // Unbind user fragment shader at end of pass
                    cs_reserve(d, 12u);
                    cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dBindShader, 3u));
                    cs_push(d, 1u);
                    cs_push(d, 0u);
                    break;
                case CmdKind::kBindPipeline: {
                    flush_tri_batch(d);
                    cur_pipe = static_cast<const VkPipeline_T*>(c.ptr);
                    if (cur_pipe) {
                        emit_pipe_state();
                        const uint32_t fs_gpu_id = (cur_pipe->fs && cur_pipe->fs->active) ? cur_pipe->fs->gpu_shader_id : 0u;
                        cs_reserve(d, 12u);
                        cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dBindShader, 3u));
                        cs_push(d, 1u);
                        cs_push(d, fs_gpu_id);
                    }
                    break;
                }
                case CmdKind::kBindDescriptorSet: {
                    flush_tri_batch(d);
                    const auto* ds = static_cast<const VkDescriptorSet_T*>(c.ptr);
                    if (ds && ds->active) {
                        if (ds->bound_image && ds->bound_image->active) {
                            d.bound_tex_gem = ds->bound_image->gem_handle;
                        }
                        d.bound_sampler = ds->bound_sampler;
                        emit_pipe_state();
                    }
                    break;
                }
                case CmdKind::kSetViewport:
                    vp = ViewportState{c.f[0], c.f[1], c.f[2], c.f[3], c.f[4], c.f[5]};
                    break;
                case CmdKind::kSetScissor:
                    flush_tri_batch(d);
                    scissor_en = (c.u0 != 0u || c.u1 != 0u || c.u2 < d.swapchain.width || c.u3 < d.swapchain.height);
                    cs_reserve(d, 20u);
                    cs_push(d, abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetScissor, 5u));
                    cs_push(d, c.u0); cs_push(d, c.u1); cs_push(d, c.u2); cs_push(d, c.u3);
                    emit_pipe_state();
                    break;
                case CmdKind::kPushConstants:
                    if (c.u0 == 0u && c.u1 >= 64u) {
                        for (int k = 0; k < 16; ++k) mvp.m[k] = c.f[k];
                    }
                    break;
                case CmdKind::kBindVertexBuffer:
                    cur_vb = static_cast<const VkBuffer_T*>(c.ptr);
                    cur_vb_off = c.offset;
                    break;
                case CmdKind::kBindIndexBuffer:
                    cur_ib = static_cast<const VkBuffer_T*>(c.ptr);
                    cur_ib_off = c.offset;
                    cur_ib_type = static_cast<VkIndexType>(c.u0);
                    break;
                case CmdKind::kDraw: {
                    if (!cur_pipe || !cur_vb || !cur_vb->mem || cur_pipe->vlayout.stride == 0u) break;
                    const uint8_t* base = cur_vb->mem->ptr + cur_vb->mem_off + cur_vb_off;
                    const uint32_t vcnt = c.u0, vfirst = c.u1;
                    const bool tex_en = cur_pipe->ff_key.has_tex0 && d.bound_tex_gem != 0u;
                    const uint32_t tgem = tex_en ? d.bound_tex_gem : 0u;
                    auto emit_tri_idx = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
                        ClipVertex cv0 = fetch_vertex(base, cur_pipe->vlayout, i0, mvp);
                        ClipVertex cv1 = fetch_vertex(base, cur_pipe->vlayout, i1, mvp);
                        ClipVertex cv2 = fetch_vertex(base, cur_pipe->vlayout, i2, mvp);
                        ScreenTri clipped[gpu::core::util::kMaxClippedTris]{};
                        const size_t n = gpu::core::util::clip_and_project_tri(
                            cv0, cv1, cv2, vp, cur_pipe->raster.cull, clipped);
                        for (size_t t = 0u; t < n; ++t) push_screen_tri(d, clipped[t], tex_en, tgem);
                    };
                    if (cur_pipe->topology == PrimitiveTopology::kTriangleStrip) {
                        for (uint32_t k = 0u; k + 2u < vcnt; ++k) {
                            if ((k & 1u) == 0u) emit_tri_idx(vfirst + k, vfirst + k + 1u, vfirst + k + 2u);
                            else                emit_tri_idx(vfirst + k + 1u, vfirst + k, vfirst + k + 2u);
                        }
                    } else if (cur_pipe->topology == PrimitiveTopology::kTriangleFan) {
                        for (uint32_t k = 1u; k + 1u < vcnt; ++k) {
                            emit_tri_idx(vfirst, vfirst + k, vfirst + k + 1u);
                        }
                    } else {
                        for (uint32_t k = 0u; k + 2u < vcnt; k += 3u) {
                            emit_tri_idx(vfirst + k, vfirst + k + 1u, vfirst + k + 2u);
                        }
                    }
                    break;
                }
                case CmdKind::kDrawIndexed: {
                    if (!cur_pipe || !cur_vb || !cur_vb->mem || !cur_ib || !cur_ib->mem || cur_pipe->vlayout.stride == 0u) break;
                    const uint8_t* vbase = cur_vb->mem->ptr + cur_vb->mem_off + cur_vb_off;
                    const uint8_t* ibase = cur_ib->mem->ptr + cur_ib->mem_off + cur_ib_off;
                    const uint32_t icnt = c.u0, ifirst = c.u1;
                    const int32_t voff = static_cast<int32_t>(c.u2);
                    const bool tex_en = cur_pipe->ff_key.has_tex0 && d.bound_tex_gem != 0u;
                    const uint32_t tgem = tex_en ? d.bound_tex_gem : 0u;
                    auto rd_idx = [&](uint32_t pos) -> uint32_t {
                        const uint32_t raw = (cur_ib_type == VK_INDEX_TYPE_UINT32)
                            ? reinterpret_cast<const uint32_t*>(ibase)[ifirst + pos]
                            : static_cast<uint32_t>(reinterpret_cast<const uint16_t*>(ibase)[ifirst + pos]);
                        return static_cast<uint32_t>(static_cast<int32_t>(raw) + voff);
                    };
                    auto emit_tri_idx = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
                        ClipVertex cv0 = fetch_vertex(vbase, cur_pipe->vlayout, i0, mvp);
                        ClipVertex cv1 = fetch_vertex(vbase, cur_pipe->vlayout, i1, mvp);
                        ClipVertex cv2 = fetch_vertex(vbase, cur_pipe->vlayout, i2, mvp);
                        ScreenTri clipped[gpu::core::util::kMaxClippedTris]{};
                        const size_t n = gpu::core::util::clip_and_project_tri(
                            cv0, cv1, cv2, vp, cur_pipe->raster.cull, clipped);
                        for (size_t t = 0u; t < n; ++t) push_screen_tri(d, clipped[t], tex_en, tgem);
                    };
                    if (cur_pipe->topology == PrimitiveTopology::kTriangleStrip) {
                        for (uint32_t k = 0u; k + 2u < icnt; ++k) {
                            if ((k & 1u) == 0u) emit_tri_idx(rd_idx(k), rd_idx(k + 1u), rd_idx(k + 2u));
                            else                emit_tri_idx(rd_idx(k + 1u), rd_idx(k), rd_idx(k + 2u));
                        }
                    } else if (cur_pipe->topology == PrimitiveTopology::kTriangleFan) {
                        for (uint32_t k = 1u; k + 1u < icnt; ++k) {
                            emit_tri_idx(rd_idx(0u), rd_idx(k), rd_idx(k + 1u));
                        }
                    } else {
                        for (uint32_t k = 0u; k + 2u < icnt; k += 3u) {
                            emit_tri_idx(rd_idx(k), rd_idx(k + 1u), rd_idx(k + 2u));
                        }
                    }
                    break;
                }
                }
            }
        }
    }

    flush_tri_batch(d);
    cs_flush(d);
    if (fence && fence->active) fence->signaled = true;
    return VK_SUCCESS;
}
