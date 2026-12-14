// NVIDIA GF100 programmable shader objects in the shared code segment
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "accel.h"

namespace fb::nvf {

// Driver object behind the opaque gpu::pipe::Shader handle.
struct Program {
    uint32_t stage = 0;       // 0 vertex, 1 fragment (gpu::pipe stage index)
    uint64_t off = 0, bytes = 0; // SPH + code in the code segment, relative to CODE_ADDRESS
    uint8_t gprs = 0;
    uint32_t local_bytes = 0; // per-thread local memory the TLS area must cover
    uint32_t cbuf_mask = 0;   // IR constant buffer bindings read
    uint32_t tex_mask = 0;    // IR texture units read
    uint32_t input_mask = 0;  // VS: generic attribute locations read
    uint8_t clip_mask = 0;    // VS: clip distances written
    bool writes_depth = false, kills = false, early_z = false;
};

inline Program* prog(gpu::pipe::Shader* s) { return reinterpret_cast<Program*>(s); }
inline gpu::pipe::Shader* handle(Program* p) { return reinterpret_cast<gpu::pipe::Shader*>(p); }

Program* program_create(Device& d, const gpu::shader::Module& ir);
void program_destroy(Device& d, Program* p);
void pipe_forget(Device& d, const Program* p); // drop cached bindings before the object is freed

} // namespace fb::nvf
