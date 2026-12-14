// gpu-srv programmable pipeline command decoding and per-client state
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "drivers/fb_drv.h"

namespace gpusrv {

// A GEM object as the pipeline sees it. cpu is always valid; vram only when in_vram.
struct BoView {
    uint8_t* cpu = nullptr;
    uint64_t vram = 0;
    uint64_t size = 0;
    bool in_vram = false;
    uint32_t width = 0, height = 0, pitch = 0, bpp = 0, flags = 0;
    uint8_t tex_fmt = 0;
    gpu::pipe::Texture tex; // typed textures (fmt != kNone)
};

// Implemented by the server core (BO table owner).
bool bo_view(fb::FbDev* dev, uint32_t handle, uint32_t pid, BoView& out);

// Software execution of the pipeline for drivers without pipe hooks.
struct SwBackend {
    void* (*shader_create)(const gpu::shader::Module& ir) = nullptr;
    void (*shader_destroy)(void* sh) = nullptr;
    bool (*draw)(const gpu::pipe::State& st, const gpu::pipe::Draw& d) = nullptr;
    bool (*clear)(const gpu::pipe::State& st, const gpu::pipe::Clear& c) = nullptr;
    bool (*blit)(const gpu::pipe::Surface& dst, const gpu::pipe::Rect& dr, const gpu::pipe::Surface& src,
                 const gpu::pipe::Rect& sr, abi::PipeFilter filter) = nullptr;
};
extern const SwBackend g_sw_backend;

struct PipeClient;
PipeClient* pipe_client_create();
void pipe_client_destroy(fb::FbDev* dev, PipeClient* pc);

constexpr bool is_pipe_op(abi::GpuCmdOp op) {
    return op >= abi::GpuCmdOp::kPipeShaderCreate && op <= abi::GpuCmdOp::kPipeBlit;
}

// Executes one validated-length command (words includes the header). Returns 0 or a negative kErr*.
int32_t pipe_exec(fb::FbDev* dev, PipeClient& pc, uint32_t pid, const uint8_t* cmd, uint32_t words);

} // namespace gpusrv
