// Software execution of the programmable pipeline (interpreted shaders, GL 2.1 / Vulkan 1.0 rasterization)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/pipe.h"

// Fallback for drivers without a programmable backend. Shaders are compiled once with
// sw_shader_create() (same contract as FbDev::pipe_shader_create) and the returned handle is
// stored in State::vs / State::fs. A draw whose vs/fs handle is null but whose vs_ir/fs_ir is set
// compiles that module just for the draw (correct, but slow). Without a fragment shader only
// depth/stencil are processed. Mem offsets are relative to vram; with vram == nullptr they are CPU
// addresses (gpu-srv software mode). All Mem ranges are re-checked against vram_size; memory outside
// a range is never read or written (out-of-range vertex, index and texel fetches return 0).
namespace gpu::sw {

pipe::Shader* sw_shader_create(const shader::Module& ir); // ir must have passed shader::validate()
void sw_shader_destroy(pipe::Shader* sh);

bool sw_pipe_draw(uint8_t* vram, uint64_t vram_size, const pipe::State& st, const pipe::Draw& draw);
bool sw_pipe_clear(uint8_t* vram, uint64_t vram_size, const pipe::State& st, const pipe::Clear& clear);
// Scaled copy between color surfaces with format conversion; same-format unscaled copies are exact
// (and the only form allowed for depth/stencil). Rects must lie inside both surfaces.
bool sw_pipe_blit(uint8_t* vram, uint64_t vram_size, const pipe::Surface& dst, const pipe::Rect& dr,
                  const pipe::Surface& src, const pipe::Rect& sr, abi::PipeFilter filter);

} // namespace gpu::sw
