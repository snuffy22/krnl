// Software pipeline backend binding for gpu-srv
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gpu-srv/pipe_srv.h"
#include "core/util/sw_pipe.h"

namespace gpusrv {
namespace {

// Software mode Mem ranges carry CPU addresses of validated BO ranges.
constexpr uint64_t kCpuSpace = ~uint64_t{0};

void* shader_create(const gpu::shader::Module& ir) { return gpu::sw::sw_shader_create(ir); }
void shader_destroy(void* sh) { gpu::sw::sw_shader_destroy(static_cast<gpu::pipe::Shader*>(sh)); }
bool draw(const gpu::pipe::State& st, const gpu::pipe::Draw& d) { return gpu::sw::sw_pipe_draw(nullptr, kCpuSpace, st, d); }
bool clear(const gpu::pipe::State& st, const gpu::pipe::Clear& c) { return gpu::sw::sw_pipe_clear(nullptr, kCpuSpace, st, c); }
bool blit(const gpu::pipe::Surface& dst, const gpu::pipe::Rect& dr, const gpu::pipe::Surface& src,
          const gpu::pipe::Rect& sr, abi::PipeFilter filter) {
    return gpu::sw::sw_pipe_blit(nullptr, kCpuSpace, dst, dr, src, sr, filter);
}

} // namespace

constinit const SwBackend g_sw_backend{shader_create, shader_destroy, draw, clear, blit};

} // namespace gpusrv
