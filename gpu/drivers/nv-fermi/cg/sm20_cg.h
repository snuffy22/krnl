// NVIDIA Fermi (SM20) shader compiler: vendor-neutral shader IR to SPH + machine code
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/shader/ir.h"
#include "core/vec.h"
#include <stdint.h>

namespace fb::nvf {

// Driver contract:
//  - code = 20 SPH words followed by instructions; upload as one block at a 0x40 aligned SP_START_ID,
//    SP_GPR_ALLOC = gprs. local_bytes > 0 needs the TLS window (l[] per thread, already in the SPH).
//  - IR constant buffer binding b is hardware c[b + 1]; c[0] is the driver buffer:
//      0x00 vec4 (rt_width, rt_height, 1 / rt_width, 1 / rt_height)
//      0x10 vec4 (fragcoord_y_scale, fragcoord_y_offset, pointcoord_t_scale, pointcoord_t_offset)
//    FP kFragCoord.y and kPointCoord.y (t) are transformed with these.
//  - IR sampler unit u uses TIC index u and TSC index u.
//  - Varyings by semantic: sm20_attr_addr(). FP colour output n goes to render target n.
struct Sm20Options {
    uint32_t max_gprs = 63;          // R0..R62 (R63 is RZ); raised to cover the FP output registers
    uint32_t max_local_bytes = 2048; // l[] per thread available in the driver's TLS
    bool flatshade = false;          // smooth FP kColor inputs use flat interpolation (glShadeModel)
    bool color0_broadcast = false;   // SPH writes colour 0 to all render targets (gl_FragColor)
};

struct Sm20Program {
    gpu::Vec<uint32_t> code;   // SPH followed by instructions
    uint32_t gprs = 0;         // SP_GPR_ALLOC (>= 4)
    uint32_t local_bytes = 0;  // temp arrays + spills per thread, 16 byte aligned
    uint32_t cbuf_mask = 0;    // hardware c[] banks read (bit 0 = driver c[0])
    uint32_t tex_mask = 0;     // TIC / TSC indices used
    uint32_t attr_mask = 0;    // VP: generic attribute locations read (VERTEX_ATTRIB_FORMAT(n))
    uint8_t clip_mask = 0;     // VP: clip distances written
    uint8_t color_mask = 0;    // FP: render targets written
    bool kills = false;        // FP: discard (SPH kill flag set)
    bool writes_depth = false; // FP: depth output (SPH flag set; deactivate ZCULL as Mesa does)
    bool early_depth = false;  // FP: module allows early fragment tests (no discard / depth write)
    bool point_size = false;   // VP: writes point size
    bool vertex_id = false, instance_id = false; // VP: system value inputs
    uint32_t insns = 0;        // instructions
    uint32_t spills = 0;       // spilled values
};

// Compiles a module that passed gpu::shader::validate(); on failure *err describes the reason.
bool sm20_compile(const gpu::shader::Module& m, const Sm20Options& o, Sm20Program& p, const char** err);

// Attribute address (bytes in a[]) of component 0 of a VP input / VP output / FP input; ~0u if not mappable.
uint32_t sm20_attr_addr(gpu::shader::Stage stage, bool output, gpu::shader::Sem sem, uint8_t index);

} // namespace fb::nvf
