// DRM/GPU command-stream opcodes and request/response ABI
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stdint.h>

namespace abi {

// Linux DRM / DRI / GEM / KMS-inspired user-space graphics protocol over /dev/dri/card0.
// Clients submit binary DrmReq packets via write() (SHM zero-copy or inline) and read
// DrmResp packets via read(). Command streams (kDrmCsSubmit) carry packed 2D (and future
// 3D) GPU commands in a single IPC submission.

enum class DrmOp : uint32_t {
    kGetResources = 1, // Query display mode, VRAM size, capabilities, driver name
    kGemCreate    = 2, // Allocate GEM buffer object (VRAM scanout or SHM-backed BO)
    kGemClose     = 3, // Destroy GEM buffer object by handle
    kModeSetCrtc  = 4, // Bind GEM handle as active CRTC scanout framebuffer
    kPageFlip     = 5, // Flip / damage-present GEM handle to hardware scanout
    kCsSubmit     = 6, // Submit packed 2D/3D GPU command stream buffer
    kReadPixels   = 7, // Read rectangle of XRGB8888 pixels from GEM BO / scanout into client SHM
};

// Capability bits reported in DrmResp::caps
constexpr uint32_t kDrmCapDumbBuffer = 1u << 0; // CPU-accessible SHM GEM buffers
constexpr uint32_t kDrmCapVramBo     = 1u << 1; // VRAM-backed scanout/offscreen BOs
constexpr uint32_t kDrmCapPageFlip   = 1u << 2; // KMS page flip & damage present
constexpr uint32_t kDrmCap2dAccel    = 1u << 3; // 2D command stream (fill, blit, text)
constexpr uint32_t kDrmCap3dAccel    = 1u << 4; // 3D command stream (VirGL/Matrox)
constexpr uint32_t kDrmCapDualTex    = 1u << 5; // Single-pass dual-TMU multitexture (Matrox G400/G450/G550)
constexpr uint32_t kDrmCapWarp1      = 1u << 6; // Float-native single-TMU WARP (Matrox G200/G400/G450/G550)
constexpr uint32_t kDrmCapTex16      = 1u << 7; // Hardware 16-bit textures (RGB565/ARGB4444/ARGB1555) + mipmaps
constexpr uint32_t kDrmCapPipe       = 1u << 9;  // Programmable pipeline commands (0x0200+), software fallback included
constexpr uint32_t kDrmCapPipeHw     = 1u << 10; // Programmable pipeline executed by the GPU
constexpr uint32_t kDrmCapStencil    = 1u << 8; // Hardware 24-bit Z + 8-bit stencil (Matrox G400/G450/G550)

// GEM allocation flags (DrmReq::flags for kGemCreate)
constexpr uint32_t kGemFlagShm         = 1u << 0; // Kernel SHM-backed (zero-copy CPU mmap)
constexpr uint32_t kGemFlagVram        = 1u << 1; // Hardware VRAM-backed (scanout/offscreen)
constexpr uint32_t kGemFlagScanout     = 1u << 2; // Primary scanout framebuffer BO
constexpr uint32_t kGemFlagDepth       = 1u << 3; // 16-bit depth (Z) buffer BO
constexpr uint32_t kGemFlagFmtRgb565   = 1u << 4; // 16-bit RGB565 texture
constexpr uint32_t kGemFlagFmtArgb4444 = 1u << 5; // 16-bit ARGB4444 texture
constexpr uint32_t kGemFlagFmtArgb1555 = 1u << 6; // 16-bit ARGB1555 texture
constexpr uint32_t kGemFlagMipmap      = 1u << 7; // Allocate mipmap chain storage (levels 1..4)
constexpr uint32_t kGemFlagBuffer      = 1u << 9;  // Linear GPU buffer of `width` bytes (vertex/index/constant data)
constexpr uint32_t kGemFlagTexture     = 1u << 10; // Typed texture/render target: width, height, fmt/levels/depth in DrmReq
constexpr uint32_t kGemFlagDepth24S8   = 1u << 8; // 32-bit packed 24-bit Z + 8-bit stencil BO

// Page flip / Present flags (DrmReq::flags for kPageFlip, optional word 6 for GpuCmdOp::kPresent)
constexpr uint32_t kPageFlipFlagVsync = 1u << 0; // Wait for VBLANK latch (tear/flicker-free double buffering)

// 3D pipeline state flags (GpuCmdOp::k3dSetState)
constexpr uint32_t k3dStateDepthTest  = 1u << 0; // Enable Z depth test
constexpr uint32_t k3dStateDepthWrite = 1u << 1; // Enable Z buffer write on pass
constexpr uint32_t k3dStateBlend      = 1u << 2; // Enable alpha blending (SRC_ALPHA, 1-SRC_ALPHA)
constexpr uint32_t k3dStateBlendAdd   = 1u << 3; // Additive blending (ONE, ONE) when k3dStateBlend is set
constexpr uint32_t k3dStateScissor    = 1u << 4; // Enable scissor clip rectangle
constexpr uint32_t k3dStateDepthLeq   = 1u << 5; // Use Z <= Zbuf (GL_LEQUAL) instead of Z < Zbuf (GL_LESS)
constexpr uint32_t k3dStateAlphaTest    = 1u << 6;  // Discard fragments with alpha < 0.5 (GL_ALPHA_TEST)
constexpr uint32_t k3dStateBlendMul     = 1u << 7;  // Multiplicative blend (DST_COLOR, ZERO) for lightmaps/multitexture
constexpr uint32_t k3dStateTexFilterLin = 1u << 8;  // Bilinear texture filtering (GL_LINEAR vs GL_NEAREST)
constexpr uint32_t k3dStateTexClampU    = 1u << 9;  // GL_CLAMP_TO_EDGE on U
constexpr uint32_t k3dStateTexClampV    = 1u << 10; // GL_CLAMP_TO_EDGE on V
constexpr uint32_t k3dStateTexMirrorU   = 1u << 11; // GL 1.4 GL_MIRRORED_REPEAT on U
constexpr uint32_t k3dStateTexMirrorV   = 1u << 12; // GL 1.4 GL_MIRRORED_REPEAT on V
constexpr uint32_t k3dStateBlendSrcCol  = 1u << 13; // Extended blend: (ONE_MINUS_DST_COLOR, ONE_MINUS_SRC_COLOR)
constexpr uint32_t k3dStateBlendDstA    = 1u << 14; // Extended blend: (DST_ALPHA, ONE_MINUS_DST_ALPHA)
constexpr uint32_t k3dStateDepthAlways  = 1u << 15; // GL_ALWAYS depth func
constexpr uint32_t k3dStateDepthGeq     = 1u << 16; // GL_GEQUAL depth func
constexpr uint32_t k3dStateDepthGt      = 1u << 17; // GL_GREATER depth func
constexpr uint32_t k3dStateDepthEq      = 1u << 18; // GL_EQUAL depth func
constexpr uint32_t k3dStateDepthNeq     = 1u << 19; // GL_NOTEQUAL depth func
constexpr uint32_t k3dStateColorSum     = 1u << 20; // GL 1.4 GL_COLOR_SUM secondary specular color addition
constexpr uint32_t k3dStateTexMod2x     = 1u << 21; // GL 1.3/1.4 GL_RGB_SCALE=2.0 (G400 TDualStage 2x modulate)
constexpr uint32_t k3dStateTexAdd       = 1u << 22; // GL 1.3/1.4 GL_ADD texture env (G400 TDualStage add)
constexpr uint32_t k3dStateTexMipmap    = 1u << 23; // Enable hardware mipmap minfilter on TMU0
constexpr uint32_t k3dStateStencilTest  = 1u << 24; // Enable hardware 8-bit stencil test (GL_STENCIL_TEST)
constexpr uint32_t k3dStateBlendMul2x   = 1u << 25; // Multiplicative 2x blend (DST_COLOR, SRC_COLOR)
constexpr uint32_t k3dStateNoColorWrite = 1u << 26; // Disable color buffer writes (glColorMask(FALSE,...))

// Stage-1 texture flags for GpuCmdOp::k3dDrawDualTexTrisZ / k3dDrawDualTexTrisF
constexpr uint32_t kDualTex1Mod2x     = 1u << 0; // Stage 1 GL_RGB_SCALE=2.0 (2x overbright lightmap)
constexpr uint32_t kDualTex1Add       = 1u << 1; // Stage 1 GL_ADD
constexpr uint32_t kDualTex1Decal     = 1u << 2; // Stage 1 GL_DECAL (sky/fullbright alpha blend)
constexpr uint32_t kDualTex1FilterLin = 1u << 3; // Stage 1 bilinear filtering
constexpr uint32_t kDualTex1ClampU    = 1u << 4; // Stage 1 GL_CLAMP_TO_EDGE on U
constexpr uint32_t kDualTex1ClampV    = 1u << 5; // Stage 1 GL_CLAMP_TO_EDGE on V
constexpr uint32_t kDualTex1Mipmap    = 1u << 6; // Stage 1 hardware mipmap minfilter

// Special GEM handle 0 always refers to the active CRTC scanout framebuffer.
constexpr uint32_t kDrmHandleScanout = 0u;

// Fixed 64-byte request packet written to /dev/dri/card0.
// For kDrmCsSubmit, packed GpuCmd packets follow immediately after DrmReq in the same
// write buffer (total length = sizeof(DrmReq) + cs_bytes), or via SHM zero-copy.
struct alignas(8) DrmReq {
    uint32_t op;         // DrmOp
    uint32_t flags;      // Op-specific flags (e.g. kGemFlag*)
    uint32_t handle;     // GEM handle (kGemClose, kModeSetCrtc, kPageFlip)
    uint32_t width;      // Width in pixels (or damage rect w)
    uint32_t height;     // Height in pixels (or damage rect h)
    uint32_t bpp;        // Bits per pixel (32)
    uint32_t x;          // X offset (CRTC / damage rect)
    uint32_t y;          // Y offset (CRTC / damage rect)
    uint32_t cs_bytes;   // Byte length of command stream payload following DrmReq
    uint32_t cs_shm_id;  // Optional SHM id for large command stream (0 = inline after DrmReq)
    uint32_t cs_shm_off; // Offset inside cs_shm_id
    uint32_t fmt;        // kGemFlagTexture: PipeFmt
    uint32_t levels;     // kGemFlagTexture: mip levels (0 = 1)
    uint32_t depth;      // kGemFlagTexture: depth or array layers (0 = 1); 6 * n for cube maps
    uint32_t target;     // kGemFlagTexture: PipeTexTarget
    uint32_t reserved[1];
};
static_assert(sizeof(DrmReq) == 64, "DrmReq must be 64 bytes");

// Fixed 64-byte response packet read from /dev/dri/card0.
struct alignas(8) DrmResp {
    int32_t  status;     // 0 on success, negative kErr* on failure
    uint32_t op;         // Echoed DrmOp
    uint32_t handle;     // Allocated GEM handle (kGemCreate) or active CRTC handle
    uint32_t width;      // Active mode width
    uint32_t height;     // Active mode height
    uint32_t pitch;      // Bytes per scanline
    uint32_t bpp;        // Bits per pixel
    uint32_t size;       // BO size in bytes or total VRAM bytes
    uint32_t shm_id;     // Kernel SHM id for kGemFlagShm BO (map via kShmMap)
    uint32_t caps;       // kDrmCap* bitmask
    uint32_t vram_off;   // Offset in hardware VRAM for kGemFlagVram BO
    uint32_t fence_seq;  // Monotonic completion fence sequence number
    char     driver[16]; // Null-terminated driver name (e.g. "boot-fb", "bochs-vbe")
};
static_assert(sizeof(DrmResp) == 64, "DrmResp must be 64 bytes");

// GPU Command Stream opcodes (packed sequentially inside kDrmCsSubmit payload).
// Every command starts with a 4-byte header: (op:u16, words:u16) where `words` is the
// total command size in 32-bit words (including the 1-word header), enabling forward-
// compatible skipping and future 3D command extensions (0x0100+).
enum class GpuCmdOp : uint16_t {
    kNop          = 0x0000,
    // 2D Engine (0x0001..0x00FF)
    kFillRect     = 0x0001, // [hdr, dst_handle, x, y, w, h, rgb] (7 words)
    kBlit2d       = 0x0002, // [hdr, dst_handle, src_handle, dst_x, dst_y, src_x, src_y, w, h] (9 words)
    kBlitMono1bpp = 0x0003, // [hdr, dst_handle, x, y, w, h, fg_rgb, bg_rgb, packed_1bpp_bits...] (8+N words)
    kPresent      = 0x0004, // [hdr, src_handle, x, y, w, h, (optional flags)] (6 or 7 words)
    // 3D Engine (0x0100+, hardware Matrox G400 Gouraud / TMU textured / Z-buffer)
    k3dClear        = 0x0100, // [hdr, dst_handle, rgb] (3 words)
    k3dSetState     = 0x0101, // [hdr, zbuf_handle, state_flags] (3 words)
    k3dDrawTris     = 0x0102, // [hdr, dst_handle, tri_count, GpuVertex3d[3*tri_count]...]
    kTexUpload      = 0x0103, // [hdr, tex_handle, x, y, w, h, packed_argb8888_pixels...] (6+w*h words)
    k3dDrawTexTris  = 0x0104, // [hdr, dst_handle, tex_handle, tri_count, GpuTexVertex3d[3*tri_count]...]
    k3dClearDepth   = 0x0105, // [hdr, zbuf_handle, z16] (3 words)
    k3dDrawTrisZ    = 0x0106, // [hdr, dst_handle, tri_count, GpuVertex3dZ[3*tri_count]...]
    k3dDrawTexTrisZ = 0x0107, // [hdr, dst_handle, tex_handle, tri_count, GpuTexVertex3dZ[3*tri_count]...]
    k3dSetScissor   = 0x0108, // [hdr, x, y, w, h] (5 words)
    k3dCreateShader = 0x0109, // [hdr, shader_id, stage (0=VS,1=FS), tgsi_len, packed_tgsi...]
    k3dBindShader       = 0x010A, // [hdr, stage (0=VS,1=FS), shader_id (0=default)] (3 words)
    k3dDrawDualTexTrisZ = 0x010B, // [hdr, dst_h, tex0_h, tex1_h, tex1_flags, tri_cnt, GpuDualTexVertex3dZ[3*N]...]
    k3dDrawTexTrisF     = 0x010C, // [hdr, dst_h, tex_h, tri_cnt, GpuWarpVtx1F[3*N]...] (float-native WARP)
    k3dDrawDualTexTrisF = 0x010D, // [hdr, dst_h, tex0_h, tex1_h, tex1_flags, tri_cnt, GpuWarpVtx2F[3*N]...]
    k3dSetAlphaFunc     = 0x010E, // [hdr, func (0=never..7=always), ref8 (0..255)] (3 words)
    k3dSetFog           = 0x010F, // [hdr, enabled (0/1), rgb (0x00RRGGBB)] (3 words)
    kTexUpload16        = 0x0110, // [hdr, tex_h, level, x, y, w, h, packed_u16_pixels...] (7 + ceil(w*h/2) words)
    kTexUploadLevel     = 0x0111, // [hdr, tex_h, level, x, y, w, h, packed_argb8888...] (7 + w*h words)
    k3dSetStencil       = 0x0112, // [hdr, func, ref, mask, writemask, sfail, zfail, zpass] (8 words)
    k3dClearDepthStencil= 0x0113, // [hdr, zbuf_h, z24_s8, clear_mask (1=Z, 2=S, 3=both)] (4 words)
    // Programmable pipeline (0x0200+, kDrmCapPipe). Handles are GEM handles; shader ids are per client.
    // Floats are IEEE-754 single precision; state persists per client until changed.
    kPipeShaderCreate   = 0x0200, // [hdr, id, nbytes, gpu::shader wire module...]
    kPipeShaderDestroy  = 0x0201, // [hdr, id]
    kPipeBindShaders    = 0x0202, // [hdr, vs_id, fs_id]
    kPipeSetTargets     = 0x0203, // [hdr, ncolor (0..8), zs_handle (kPipeNone), zs_level, zs_layer,
                                  //  (color_handle, level, layer) * ncolor]; layer = array layer, cube face or 3D slice
    kPipeSetViewport    = 0x0204, // [hdr, x, y, w, h (f32, h < 0 flips), znear, zfar (f32)]
    kPipeSetScissor     = 0x0205, // [hdr, enable, x, y, w, h]
    kPipeSetBlend       = 0x0206, // [hdr, rt, enable, src_rgb, dst_rgb, eq_rgb, src_a, dst_a, eq_a, color_mask]
    kPipeSetBlendColor  = 0x0207, // [hdr, r, g, b, a (f32)]
    kPipeSetDepthStencil= 0x0208, // [hdr, flags (kPipeDs*), zfunc, front PipeStencil (7), back PipeStencil (7)]
    kPipeSetRaster      = 0x0209, // [hdr, flags (kPipeRs*), cull, poly_front, poly_back, offset_factor, offset_units,
                                  //  offset_clamp, point_size, line_width (f32), clip_mask]
    kPipeSetVertexBuffer= 0x020A, // [hdr, slot, handle (kPipeNone), offset, stride, divisor (0 = per vertex)]
    kPipeSetVertexAttribs=0x020B, // [hdr, count, PipeAttrib * count] (replaces all attribute bindings)
    kPipeSetAttribValue = 0x020C, // [hdr, location, 4 x 32-bit] (current value of an unbound attribute)
    kPipeSetIndexBuffer = 0x020D, // [hdr, handle (kPipeNone), offset, index_bytes (1, 2, 4), restart_en, restart_index]
    kPipeSetConstants   = 0x020E, // [hdr, stage, binding, nbytes, data...] (inline, replaces the binding)
    kPipeBindConstBuffer= 0x020F, // [hdr, stage, binding, handle (kPipeNone), offset, size]
    kPipeSetTexture     = 0x0210, // [hdr, stage, unit, handle (kPipeNone), target, swizzle (4 x u8), base_level, max_level]
    kPipeSetSampler     = 0x0211, // [hdr, stage, unit, wrap_s, wrap_t, wrap_r, min, mag, mip, lod_bias, min_lod, max_lod (f32),
                                  //  max_aniso, compare (kPipeNone = off), border r, g, b, a (f32)]
    kPipeDraw           = 0x0212, // [hdr, prim, first, count, instances, base_instance]
    kPipeDrawIndexed    = 0x0213, // [hdr, prim, first_index, count, base_vertex (i32), instances, base_instance]
    kPipeClear          = 0x0214, // [hdr, mask (kPipeClear*), r, g, b, a, depth (f32), stencil]
    kBufWrite           = 0x0215, // [hdr, handle, offset, nbytes, data...]
    kTexWrite           = 0x0216, // [hdr, handle, level, layer, x, y, w, h, data... (texture format, packed rows)]
    kPipeCopyBuffer     = 0x0217, // [hdr, dst_handle, dst_off, src_handle, src_off, nbytes]
    kPipeBlit           = 0x0218, // [hdr, dst_handle, dst_level, dst_layer, dx, dy, dw, dh, src_handle, src_level,
                                  //  src_layer, sx, sy, sw, sh, filter (PipeFilter)] color surfaces, scaled + converted
};

constexpr uint32_t kPipeNone = 0xffffffffu;

// Pixel and vertex formats of the programmable pipeline (memory order as named, little-endian words).
enum class PipeFmt : uint32_t {
    kNone = 0,
    kB8G8R8A8Unorm, kR8G8B8A8Unorm, kB5G6R5Unorm, kB4G4R4A4Unorm, kB5G5R5A1Unorm, kR8Unorm, kR8G8Unorm,
    kR16G16B16A16Float, kR32G32B32A32Float, kR32Float, kR16Float, kR10G10B10A2Unorm,
    kZ16Unorm, kZ24UnormS8Uint, kZ32Float,
    kBc1Unorm, kBc2Unorm, kBc3Unorm, // DXT1/3/5
    // Additional vertex formats
    kR32G32Float, kR32G32B32Float, kR16G16Float,
    kR8G8B8A8Snorm, kR8G8B8A8Uint, kR8G8B8A8Sint, kR16G16Unorm, kR16G16Snorm, kR16G16B16A16Unorm,
    kR16G16B16A16Snorm, kR16G16Sint, kR16G16B16A16Sint, kR32Uint, kR32G32Uint, kR32G32B32Uint,
    kR32G32B32A32Uint, kR32Sint, kR32G32Sint, kR32G32B32Sint, kR32G32B32A32Sint, kR8G8B8A8Uscaled,
    kR16G16Sscaled, kR16G16B16A16Sscaled,
    kCount
};

enum class PipePrim : uint32_t { kPoints, kLines, kLineLoop, kLineStrip, kTriangles, kTriangleStrip, kTriangleFan };
enum class PipeCompare : uint32_t { kNever, kLess, kEqual, kLessEqual, kGreater, kNotEqual, kGreaterEqual, kAlways };
enum class PipeStencilOp : uint32_t { kKeep, kZero, kReplace, kIncrSat, kDecrSat, kInvert, kIncrWrap, kDecrWrap };
enum class PipeBlendFactor : uint32_t {
    kZero, kOne, kSrcColor, kOneMinusSrcColor, kDstColor, kOneMinusDstColor, kSrcAlpha, kOneMinusSrcAlpha,
    kDstAlpha, kOneMinusDstAlpha, kConstColor, kOneMinusConstColor, kConstAlpha, kOneMinusConstAlpha, kSrcAlphaSaturate,
};
enum class PipeBlendEq : uint32_t { kAdd, kSubtract, kReverseSubtract, kMin, kMax };
enum class PipeCull : uint32_t { kNone, kFront, kBack, kFrontAndBack };
enum class PipePolyMode : uint32_t { kFill, kLine, kPoint };
enum class PipeWrap : uint32_t { kRepeat, kMirroredRepeat, kClampToEdge, kClampToBorder, kMirrorClampToEdge };
enum class PipeFilter : uint32_t { kNearest, kLinear };
enum class PipeMipFilter : uint32_t { kNone, kNearest, kLinear };
enum class PipeTexTarget : uint32_t { k1D, k2D, k3D, kCube, k1DArray, k2DArray, kCubeArray, kRect };

// PipeTexture swizzle selectors
constexpr uint8_t kPipeSwzR = 0, kPipeSwzG = 1, kPipeSwzB = 2, kPipeSwzA = 3, kPipeSwz0 = 4, kPipeSwz1 = 5;

constexpr uint32_t kPipeDsDepthTest  = 1u << 0;
constexpr uint32_t kPipeDsDepthWrite = 1u << 1;
constexpr uint32_t kPipeDsStencil    = 1u << 2;

// Front facing when area = -1/2 * sum(x_i * y_(i+1) - x_(i+1) * y_i) over framebuffer coordinates (y down) is
// positive with kPipeRsFrontCcw set, or negative without (Vulkan's definition: visually counter-clockwise).
constexpr uint32_t kPipeRsFrontCcw      = 1u << 0;
constexpr uint32_t kPipeRsOffsetFill    = 1u << 1;
constexpr uint32_t kPipeRsOffsetLine    = 1u << 2;
constexpr uint32_t kPipeRsOffsetPoint   = 1u << 3;
constexpr uint32_t kPipeRsProgPointSize = 1u << 4; // point size from the vertex shader
constexpr uint32_t kPipeRsPointSprite   = 1u << 5;
constexpr uint32_t kPipeRsFlatFirst     = 1u << 6; // provoking vertex is the first (Vulkan) instead of the last (GL)
constexpr uint32_t kPipeRsClipHalfZ     = 1u << 7; // clip-space z in [0, w] (Vulkan) instead of [-w, w] (GL)
constexpr uint32_t kPipeRsDepthClamp    = 1u << 8;
constexpr uint32_t kPipeRsFragCoordLowerLeft = 1u << 9; // FragCoord.y counted from the bottom (GL window origin)
constexpr uint32_t kPipeRsLineSmooth    = 1u << 10;
constexpr uint32_t kPipeRsPointSpriteLowerLeft = 1u << 11; // PointCoord.t origin at the bottom

constexpr uint32_t kPipeClearColor   = 1u << 0;
constexpr uint32_t kPipeClearDepth   = 1u << 1;
constexpr uint32_t kPipeClearStencil = 1u << 2;
constexpr uint32_t kPipeClearNoMasks = 1u << 8; // ignore write masks (Vulkan); scissor still applies

struct PipeStencil {
    uint32_t func, fail, zfail, zpass, ref, mask, writemask;
};
static_assert(sizeof(PipeStencil) == 28);

struct PipeAttrib {
    uint32_t location, slot, fmt, offset;
};
static_assert(sizeof(PipeAttrib) == 16);

struct alignas(4) GpuVertex3d {
    int32_t  x;
    int32_t  y;
    uint32_t rgb; // 0x00RRGGBB
};
static_assert(sizeof(GpuVertex3d) == 12, "GpuVertex3d must be 12 bytes");

struct alignas(4) GpuVertex3dZ {
    int32_t  x;
    int32_t  y;
    int32_t  z;   // 16-bit depth 0..65535 (0 = near, 65535 = far)
    uint32_t rgb; // 0x00RRGGBB
};
static_assert(sizeof(GpuVertex3dZ) == 16, "GpuVertex3dZ must be 16 bytes");

struct alignas(4) GpuTexVertex3d {
    int32_t  x;   // screen X (pixels)
    int32_t  y;   // screen Y (pixels)
    uint32_t rgb; // diffuse lighting modulation 0x00RRGGBB (0x00FFFFFF = unlit/full)
    int32_t  u;   // normalized U in 16.16 fixed-point (65536 = 1.0)
    int32_t  v;   // normalized V in 16.16 fixed-point (65536 = 1.0)
    int32_t  q;   // perspective 1/w in 16.16 fixed-point (65536 = 1.0 affine)
};
static_assert(sizeof(GpuTexVertex3d) == 24, "GpuTexVertex3d must be 24 bytes");

struct alignas(4) GpuTexVertex3dZ {
    int32_t  x;   // screen X (pixels)
    int32_t  y;   // screen Y (pixels)
    int32_t  z;   // 16-bit depth 0..65535 (0 = near, 65535 = far)
    uint32_t rgb; // diffuse lighting modulation 0x00RRGGBB (0x00FFFFFF = unlit/full)
    int32_t  u;   // normalized U in 16.16 fixed-point (65536 = 1.0)
    int32_t  v;   // normalized V in 16.16 fixed-point (65536 = 1.0)
    int32_t  q;   // perspective 1/w in 16.16 fixed-point (65536 = 1.0 affine)
};
static_assert(sizeof(GpuTexVertex3dZ) == 28, "GpuTexVertex3dZ must be 28 bytes");

struct alignas(4) GpuDualTexVertex3dZ {
    int32_t  x;   // screen X (pixels)
    int32_t  y;   // screen Y (pixels)
    int32_t  z;   // 16-bit depth 0..65535 (0 = near, 65535 = far)
    uint32_t rgb; // diffuse lighting modulation 0xAARRGGBB
    int32_t  u0;  // TMU0 normalized U in 16.16 fixed-point
    int32_t  v0;  // TMU0 normalized V in 16.16 fixed-point
    int32_t  q;   // perspective 1/w in 16.16 fixed-point
    int32_t  u1;  // TMU1 normalized U in 16.16 fixed-point
    int32_t  v1;  // TMU1 normalized V in 16.16 fixed-point
};
static_assert(sizeof(GpuDualTexVertex3dZ) == 36, "GpuDualTexVertex3dZ must be 36 bytes");

struct alignas(4) GpuWarpVtx1F {
    float    x, y, z, rhw;
    uint32_t color, specular;
    float    u0, v0;
};
static_assert(sizeof(GpuWarpVtx1F) == 32, "GpuWarpVtx1F must be 32 bytes");

struct alignas(4) GpuWarpVtx2F {
    float    x, y, z, rhw;
    uint32_t color, specular;
    float    u0, v0, u1, v1;
};
static_assert(sizeof(GpuWarpVtx2F) == 40, "GpuWarpVtx2F must be 40 bytes");

inline constexpr uint32_t gpu_cmd_hdr(GpuCmdOp op, uint16_t words) {
    return static_cast<uint32_t>(static_cast<uint16_t>(op)) |
           (static_cast<uint32_t>(words) << 16);
}

inline constexpr GpuCmdOp gpu_cmd_op(uint32_t hdr) {
    return static_cast<GpuCmdOp>(hdr & 0xFFFFu);
}

inline constexpr uint16_t gpu_cmd_words(uint32_t hdr) {
    return static_cast<uint16_t>((hdr >> 16) & 0xFFFFu);
}

} // namespace abi
