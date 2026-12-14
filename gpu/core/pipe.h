// Vendor-neutral programmable pipeline state handed from gpu-srv to drivers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/drm.h"
#include "core/shader/ir.h"
#include <stddef.h>
#include <stdint.h>

// gpu-srv decodes the client command stream, resolves GEM handles to VRAM ranges, validates every
// size and offset against the backing objects, and passes a complete state snapshot per draw.
// Drivers diff it against what they emitted last; `dirty` is a hint, not a contract.
namespace gpu::pipe {

using abi::PipeFmt;

struct FmtInfo {
    uint8_t bytes;     // per pixel, or per 4x4 block when compressed
    uint8_t comps;     // 1..4
    uint8_t kind;      // kUnorm, kSnorm, kUint, kSint, kFloat, kUscaled, kSscaled, kDepth
    bool compressed;
    bool bgra;         // vertex color data stored B, G, R, A
};
enum : uint8_t { kUnorm, kSnorm, kUint, kSint, kFloat, kUscaled, kSscaled, kDepth };
const FmtInfo& fmt_info(PipeFmt f);
bool fmt_is_texture(PipeFmt f); // usable as texture / render target
bool fmt_is_vertex(PipeFmt f);  // usable as vertex attribute

constexpr uint32_t kMaxTargets = 8, kMaxVertexBuffers = 16, kMaxAttribs = 16, kMaxCbufs = 16, kMaxUnits = 32;
constexpr uint32_t kStages = 2;

// Memory range a driver may access; size is the validated extent from vram.
struct Mem {
    uint64_t vram = 0;
    uint64_t size = 0;
};

// Linear surfaces: mem starts at the level/layer, pitch in bytes. A texture in a driver layout
// (FbDev::pipe_tex_size) has pitch 0: mem is the whole texture and the other fields locate the level.
struct Surface {
    Mem mem;
    uint32_t width = 0, height = 0, pitch = 0;
    PipeFmt fmt = PipeFmt::kNone;
    uint32_t level = 0, layer = 0;
    abi::PipeTexTarget target = abi::PipeTexTarget::k2D;
    uint32_t tex_width = 0, tex_height = 0, depth = 1, levels = 1; // driver layout only
    bool valid() const { return fmt != PipeFmt::kNone; }
};

// Texture as allocated by gpu-srv: levels laid out by the driver's tex_layout() (or linear tightly packed).
struct Texture {
    Mem mem;
    PipeFmt fmt = PipeFmt::kNone;
    abi::PipeTexTarget target = abi::PipeTexTarget::k2D;
    uint32_t width = 0, height = 0, depth = 1, levels = 1;
    uint8_t swizzle[4] = {abi::kPipeSwzR, abi::kPipeSwzG, abi::kPipeSwzB, abi::kPipeSwzA};
    uint32_t base_level = 0, max_level = 1000;
    uint32_t serial = 0; // changes when the texture object is re-created
};

struct Sampler {
    abi::PipeWrap wrap[3] = {abi::PipeWrap::kRepeat, abi::PipeWrap::kRepeat, abi::PipeWrap::kRepeat};
    abi::PipeFilter min = abi::PipeFilter::kNearest, mag = abi::PipeFilter::kLinear;
    abi::PipeMipFilter mip = abi::PipeMipFilter::kLinear;
    float lod_bias = 0.0f, min_lod = -1000.0f, max_lod = 1000.0f;
    uint32_t max_aniso = 1;
    uint32_t compare = abi::kPipeNone; // PipeCompare for shadow samplers
    float border[4] = {};
};

struct TexBinding {
    Texture tex;
    Sampler samp;
    bool bound() const { return tex.fmt != PipeFmt::kNone; }
};

// Constant data: inline CPU bytes (GL uniforms, push constants) or a GPU buffer range (UBO).
struct CBuf {
    const uint8_t* cpu = nullptr;
    Mem mem;
    uint32_t bytes = 0;
};

struct Blend {
    bool enable = false;
    abi::PipeBlendFactor src_rgb = abi::PipeBlendFactor::kOne, dst_rgb = abi::PipeBlendFactor::kZero;
    abi::PipeBlendEq eq_rgb = abi::PipeBlendEq::kAdd;
    abi::PipeBlendFactor src_a = abi::PipeBlendFactor::kOne, dst_a = abi::PipeBlendFactor::kZero;
    abi::PipeBlendEq eq_a = abi::PipeBlendEq::kAdd;
    uint8_t color_mask = 0xf;
};

struct Stencil {
    abi::PipeCompare func = abi::PipeCompare::kAlways;
    abi::PipeStencilOp fail = abi::PipeStencilOp::kKeep, zfail = abi::PipeStencilOp::kKeep,
                       zpass = abi::PipeStencilOp::kKeep;
    uint8_t ref = 0, mask = 0xff, writemask = 0xff;
};

struct DepthStencil {
    bool depth_test = false, depth_write = false, stencil = false;
    abi::PipeCompare depth_func = abi::PipeCompare::kLess;
    Stencil front, back;
};

struct Raster {
    uint32_t flags = abi::kPipeRsFrontCcw; // kPipeRs*
    abi::PipeCull cull = abi::PipeCull::kNone;
    abi::PipePolyMode poly_front = abi::PipePolyMode::kFill, poly_back = abi::PipePolyMode::kFill;
    float offset_factor = 0.0f, offset_units = 0.0f, offset_clamp = 0.0f;
    float point_size = 1.0f, line_width = 1.0f;
    uint32_t clip_mask = 0; // enabled clip distances
};

// Framebuffer coordinates: origin top-left, y down. xw = x + (xn + 1) w / 2, yw = y + (yn + 1) h / 2
// (negative h flips), zw = znear + zn (zfar - znear) with half-z clip, else (zn + 1) / 2 scaled.
struct Viewport {
    float x = 0, y = 0, w = 0, h = 0, znear = 0, zfar = 1;
};

struct Rect {
    uint32_t x = 0, y = 0, w = 0, h = 0;
};

struct VertexBuffer {
    Mem mem; // starts at the bound offset
    uint32_t stride = 0, divisor = 0;
};

struct Attrib {
    uint8_t location = 0, slot = 0;
    PipeFmt fmt = PipeFmt::kNone;
    uint32_t offset = 0;
};

struct IndexBuffer {
    Mem mem;
    uint32_t index_bytes = 0; // 0 = unbound
    bool restart = false;
    uint32_t restart_index = 0xffffffffu;
};

// Driver-compiled shader, created by FbDev::pipe_shader_create from a validated module.
struct Shader;

constexpr uint32_t kDirtyTargets = 1u << 0, kDirtyViewport = 1u << 1, kDirtyBlend = 1u << 2, kDirtyDs = 1u << 3,
                   kDirtyRaster = 1u << 4, kDirtyShaders = 1u << 5, kDirtyVertex = 1u << 6, kDirtyCbufs = 1u << 7,
                   kDirtyTextures = 1u << 8, kDirtyAll = 0x1ff;

struct State {
    uint32_t dirty = kDirtyAll;
    Surface color[kMaxTargets];
    uint32_t ncolor = 0;
    Surface zs;
    Viewport vp;
    bool scissor_en = false;
    Rect scissor;
    Blend blend[kMaxTargets];
    float blend_color[4] = {};
    DepthStencil ds;
    Raster rs;
    Shader* vs = nullptr;
    Shader* fs = nullptr;
    const shader::Module* vs_ir = nullptr; // for drivers or the fallback that need the IR at draw time
    const shader::Module* fs_ir = nullptr;
    VertexBuffer vb[kMaxVertexBuffers];
    Attrib attrib[kMaxAttribs];
    uint32_t nattrib = 0;
    uint32_t attrib_value[kMaxAttribs][4] = {}; // locations without a bound attribute read these
    IndexBuffer ib;
    CBuf cb[kStages][kMaxCbufs];
    TexBinding tex[kStages][kMaxUnits];
};

struct Draw {
    abi::PipePrim prim = abi::PipePrim::kTriangles;
    bool indexed = false;
    uint32_t first = 0, count = 0, instances = 1, base_instance = 0;
    int32_t base_vertex = 0;
};

struct Clear {
    uint32_t mask = 0; // abi::kPipeClear*
    float color[4] = {};
    float depth = 1.0f;
    uint8_t stencil = 0;
};

// Byte size of mip level `l` for a width x height texture of format f (one layer).
uint64_t level_bytes(PipeFmt f, uint32_t width, uint32_t height, uint32_t l);
// Tightly packed linear layout: offset of (level, layer) and total size; depth = layers or 3D depth.
uint64_t linear_offset(const Texture& t, uint32_t level, uint32_t layer);
uint64_t linear_size(PipeFmt f, abi::PipeTexTarget target, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels);

} // namespace gpu::pipe
